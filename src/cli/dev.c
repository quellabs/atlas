/* atlas dev: a whole cluster on this machine, for trying things out. It starts
 * a master, a worker and a supervisor, and stops them again. */
#include "cli/programs.h"
#include "core/util.h"

#include <signal.h>
#include <stdlib.h>
#include <uv.h>

#define PARTS   3
#define STOP_MS 3000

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
 * Starts all parts.
 * @param argc  number of arguments for the worker, plus one
 * @param argv  a name, and those arguments
 */
static void start_parts(int argc, char **argv) {
    char   exe[4096];
    size_t size = sizeof exe;
    if (uv_exepath(exe, &size) != 0) {
        at_die("cannot find this program");
    }

    char  *master[]     = { exe, "master", "--new-cluster", NULL };
    char  *supervisor[] = { exe, "manager", "supervisor", NULL };
    char **worker       = at_xcalloc((size_t)argc + 2, sizeof *worker);
    worker[0]           = exe;
    worker[1]           = "worker";
    for (int i = 1; i < argc; i++) {
        worker[i + 1] = argv[i];
    }

    start_part(0, exe, master);
    start_part(1, exe, worker);
    start_part(2, exe, supervisor);
    if (stopping) {
        stop_parts();
    }
    free(worker);
}

/**
 * Runs a cluster on this machine until told to stop.
 * @param argc  number of arguments
 * @param argv  the arguments, which are for the worker
 * @return      the exit status
 */
int at_dev_main(int argc, char **argv) {
    uv_signal_t signals[2];
    uv_loop_init(&loop);
    uv_timer_init(&loop, &stop_timer);
    for (int i = 0; i < 2; i++) {
        uv_signal_init(&loop, &signals[i]);
        uv_signal_start(&signals[i], on_signal, i ? SIGTERM : SIGINT);
        uv_unref((uv_handle_t *)&signals[i]);
    }

    /* Each part would need a certificate of its own. */
    uv_os_unsetenv("ATLAS_TLS");
    start_parts(argc, argv);
    uv_run(&loop, UV_RUN_DEFAULT);

    uv_close((uv_handle_t *)&stop_timer, NULL);
    uv_close((uv_handle_t *)&signals[0], NULL);
    uv_close((uv_handle_t *)&signals[1], NULL);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return exit_status;
}
