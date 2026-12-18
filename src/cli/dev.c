/* atlas dev: a whole cluster on this machine, for trying things out. It starts
 * a master, a worker and a supervisor, and stops them again. The master and
 * the supervisor run without a folder. The worker gets one, WORKER_FOLDER in
 * the current directory, with the volumes that atlas dev was given. */
#include "cli/files.h"
#include "cli/programs.h"
#include "core/util.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define PARTS         3
#define STOP_MS       3000
#define WORKER_FOLDER "atlas-dev-worker"
#define HELP          "atlas dev --help"

static uv_loop_t    loop;
static uv_timer_t   stop_timer;
static uv_process_t parts[PARTS];
static int          running[PARTS];
static int          stopping;
static int          exit_status;

/**
 * Tells all parts to stop. The containers keep running.
 */
static void stop_parts(void) {
    stopping = 1;
    for (int i = 0; i < PARTS; i++) {
        if (!running[i]) {
            continue;
        }
        uv_process_kill(&parts[i], SIGTERM);
    }
}

/**
 * Stops the parts that are still there.
 * @param timer  the timer
 */
static void on_stop_timer(uv_timer_t *timer) {
    (void)timer;
    stop_parts();
}

/**
 * Stops everything.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    if (sig == SIGINT && !stopping) {
        /* Ctrl+C went to all parts; give them time to end by themselves. */
        stopping = 1;
        uv_timer_start(&stop_timer, on_stop_timer, STOP_MS, 0);
        uv_unref((uv_handle_t *)&stop_timer);
    } else {
        stop_parts();
    }
}

/**
 * Called when a part has ended. One cannot do without the others.
 * @param p       the part
 * @param status  its exit status
 * @param sig     the signal that ended it, or 0
 */
static void on_exit_part(uv_process_t *p, int64_t status, int sig) {
    (void)status;
    (void)sig;
    running[p - parts] = 0;
    uv_close((uv_handle_t *)p, NULL);
    if (!stopping) {
        at_log("a part has ended, so the others stop too");
        exit_status = 1;
        stop_parts();
    }
}

/**
 * Starts a part.
 * @param i     its number
 * @param exe   this program
 * @param args  its arguments, with NULL at the end
 */
static void start_part(int i, const char *exe, char **args) {
    uv_stdio_container_t stdio[3] = { 0 };
    stdio[0].flags                = UV_IGNORE;
    stdio[1].flags                = UV_INHERIT_FD;
    stdio[1].data.fd              = 1;
    stdio[2].flags                = UV_INHERIT_FD;
    stdio[2].data.fd              = 2;

    uv_process_options_t o = { .exit_cb = on_exit_part, .file = exe, .args = args, .stdio_count = 3, .stdio = stdio };
    int                  r = uv_spawn(&loop, &parts[i], &o);
    if (r != 0) {
        at_log("cannot start %s: %s", args[1], uv_strerror(r));
        uv_close((uv_handle_t *)&parts[i], NULL);
        exit_status = 1;
        stopping    = 1;
        return;
    }

    running[i] = 1;
}

/**
 * Adds a volume, given as NAME=PATH, to the worker's settings. Exits if it is
 * not valid.
 * @param doc      the settings
 * @param volumes  their object of volumes
 * @param arg      the volume
 */
static void add_volume(yyjson_mut_doc *doc, yyjson_mut_val *volumes, const char *arg) {
    const char *path = strchr(arg, '=');
    if (!path || path == arg || !path[1]) {
        at_misuse(HELP, "\"%s\" is not a volume: it must be NAME=PATH", arg);
    }

    yyjson_mut_val *name = yyjson_mut_strncpy(doc, arg, (size_t)(path - arg));
    yyjson_mut_obj_add(volumes, name, yyjson_mut_strcpy(doc, path + 1));
}

/**
 * Writes the settings of the worker: the volumes that were given. Exits if
 * the arguments are not valid.
 * @param argc  number of arguments
 * @param argv  a name, and the arguments
 */
static void write_worker(int argc, char **argv) {
    yyjson_mut_doc *doc     = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root    = yyjson_mut_obj(doc);
    yyjson_mut_val *volumes = yyjson_mut_obj_add_obj(doc, root, "volumes");
    yyjson_mut_doc_set_root(doc, root);

    /* Only volumes may be given. */
    for (int i = 1; i < argc; i += 2) {
        if (strcmp(argv[i], "--volume") != 0 || i + 1 >= argc) {
            static const char *const known[] = { "--volume", NULL };
            at_bad_option(HELP, known, argv[i], NULL);
        }
        add_volume(doc, volumes, argv[i + 1]);
    }

    size_t len;
    char  *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, &len);
    char  *path = at_path_join(WORKER_FOLDER, "config.json");
    at_make_folder(WORKER_FOLDER, 0700);
    if (!text || !at_replace_file(path, text, len, AT_PRIVATE)) {
        at_die("cannot write %s", path);
    }

    free(path);
    free(text);
    yyjson_mut_doc_free(doc);
}

/**
 * Starts all parts.
 */
static void start_parts(void) {
    char   exe[4096];
    size_t size = sizeof exe;
    if (uv_exepath(exe, &size) != 0) {
        at_die("cannot find this program");
    }

    char *master[]     = { exe, "master", NULL };
    char *worker[]     = { exe, "worker", WORKER_FOLDER, NULL };
    char *supervisor[] = { exe, "supervisor", NULL };
    start_part(0, exe, master);
    start_part(1, exe, worker);
    start_part(2, exe, supervisor);
    if (stopping) {
        stop_parts();
    }
}

/**
 * Runs a cluster on this machine until told to stop.
 * @param argc  number of arguments
 * @param argv  a name, and the arguments: the worker's volumes
 * @return      the exit status
 */
int at_dev_main(int argc, char **argv) {
    uv_signal_t signals[2];
    write_worker(argc, argv);
    uv_loop_init(&loop);
    uv_timer_init(&loop, &stop_timer);
    for (int i = 0; i < 2; i++) {
        uv_signal_init(&loop, &signals[i]);
        uv_signal_start(&signals[i], on_signal, i ? SIGTERM : SIGINT);
        uv_unref((uv_handle_t *)&signals[i]);
    }

    start_parts();
    uv_run(&loop, UV_RUN_DEFAULT);

    uv_close((uv_handle_t *)&stop_timer, NULL);
    uv_close((uv_handle_t *)&signals[0], NULL);
    uv_close((uv_handle_t *)&signals[1], NULL);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return exit_status;
}
