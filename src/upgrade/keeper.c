#include "upgrade/keeper.h"

#include "core/util.h"
#include "upgrade/install.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef _WIN32
#include <io.h>
#define write  _write
#define access _access
#else
#include <unistd.h>
#endif

#define VARIABLE "ATLAS_KEEPER" /* set for the process that a keeper has started: its number */
#define READY_FD 3              /* on which that process says that it works */
#define READY_MS 60000          /* within this time */
#define OLD_MAX  9

/* ---- in the process that the keeper has started ---- */

/**
 * Prepares a process, if a keeper has started it: it ends when the keeper does.
 */
void at_keeper_child(void) {
#ifdef __linux__
    if (getenv(VARIABLE)) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
    }
#endif
}

/**
 * Tells the keeper, if there is one, that this program works. May be called
 * more than once.
 */
void at_keeper_ready(void) {
    static int told;
    if (!told && getenv(VARIABLE) && write(READY_FD, "1", 1) != 1) {
        at_log("warning: cannot tell the keeper that the program works");
    }
    told = 1;
}

/**
 * Tells the number of this process: one that the program after an upgrade
 * keeps, so that the leader knows it as the same process. It is chosen at
 * random once, and then handed on by the keeper.
 * @return  16 hexadecimal digits
 */
const char *at_keeper_process(void) {
    static char number[17];
    const char *given = getenv(VARIABLE);
    if (number[0]) {
        return number;
    }

    if (given && strlen(given) == 16 && strspn(given, "0123456789abcdef") == 16) {
        snprintf(number, sizeof number, "%s", given);
    } else {
        snprintf(number, sizeof number, "%016llx", (unsigned long long)at_random64());
    }
    return number;
}

/* ---- the keeper ---- */

static uv_loop_t    loop;
static uv_process_t process;
static uv_pipe_t    ready_pipe;
static uv_timer_t   trial_timer;
static uv_signal_t  interrupt, terminate;
static char        *old_path; /* the program from before */
static int          on_trial; /* the program has not said yet that it works */
static int          stopping;
static int          exit_status;

/**
 * Chooses where to put the program that is replaced. On Windows the file of a
 * program that is running cannot be removed.
 */
static void choose_old_path(void) {
    for (int i = 1; i <= OLD_MAX; i++) {
        char suffix[16];
        snprintf(suffix, sizeof suffix, i == 1 ? ".old" : ".old%d", i);
        free(old_path);
        old_path = at_install_file(suffix);

        /* A name that is free, or can be made free, will do. */
        uv_fs_t req;
        int     r = uv_fs_unlink(NULL, &req, old_path, NULL);
        uv_fs_req_cleanup(&req);
        if (r == 0 || r == UV_ENOENT) {
            return;
        }
    }
}

/**
 * Puts the new program in place of the old one, unless another part of Atlas
 * on this machine has done so already.
 */
static void put_new(void) {
    char *fresh = at_install_file(".new");
    FILE *there = fopen(fresh, "rb");

    /* Without a new program, another part has put it in place already. */
    if (!there) {
        free(fresh);
        return;
    }
    fclose(there);

    /* The old program moves aside for the new one; if that fails, the new
     * one is not tried again. */
    choose_old_path();
    int moved = rename(at_install_path(), old_path) == 0;
    if (!moved || rename(fresh, at_install_path()) != 0) {
        at_log("warning: cannot replace %s", at_install_path());
        at_install_refuse();
    }

    /* If nothing took the old program's place, it goes back there. */
    if (moved && access(at_install_path(), 0) != 0) {
        rename(old_path, at_install_path());
    }
    free(fresh);
}

/**
 * Puts the old program back, and remembers that the new one did not work.
 */
static void put_old_back(void) {
    uv_fs_t req;
    at_log("the new program does not work; putting the old one back");
    if (!old_path) {
        old_path = at_install_file(".old");
    }
    if (uv_fs_rename(NULL, &req, old_path, at_install_path(), NULL) != 0) {
        at_log("warning: cannot put %s back", old_path);
    }
    uv_fs_req_cleanup(&req);
    at_install_refuse();
}

/**
 * Called when the program has taken too long to say that it works.
 * @param timer  the timer
 */
static void on_trial_timeout(uv_timer_t *timer) {
    (void)timer;
    uv_process_kill(&process, SIGKILL);
}

/**
 * Provides room for what the program says.
 * @param h     the pipe
 * @param size  how much libuv would like
 * @param buf   set to the room
 */
static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    static char room[16];
    (void)h;
    (void)size;
    *buf = uv_buf_init(room, sizeof room);
}

/**
 * Called when the program says that it works.
 * @param s    the pipe
 * @param n    how much it has said, or an error
 * @param buf  what
 */
static void on_ready(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    (void)buf;
    if (n > 0) {
        on_trial = 0;
        uv_timer_stop(&trial_timer);
    } else if (n < 0) {
        uv_read_stop(s);
    }
}

/**
 * Called when the program has ended.
 * @param p       its process
 * @param status  its exit status
 * @param sig     the signal that ended it, or 0
 */
static void on_ended(uv_process_t *p, int64_t status, int sig) {
    exit_status = sig ? 128 + sig : (int)status;
    uv_timer_stop(&trial_timer);
    uv_close((uv_handle_t *)p, NULL);
    uv_close((uv_handle_t *)&ready_pipe, NULL);
}

/**
 * Passes a signal on to the program.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    stopping = 1;
    uv_process_kill(&process, sig);
}

/**
 * Runs the program until it ends.
 * @param argv  its arguments
 */
static void run_program(char **argv) {
    uv_stdio_container_t stdio[READY_FD + 1];

    /* The program gets our standard streams, and a pipe on which it says
     * that it works. */
    for (int i = 0; i < READY_FD; i++) {
        stdio[i].flags   = UV_INHERIT_FD;
        stdio[i].data.fd = i;
    }
    uv_pipe_init(&loop, &ready_pipe, 0);
    stdio[READY_FD].flags       = UV_CREATE_PIPE | UV_READABLE_PIPE | UV_WRITABLE_PIPE;
    stdio[READY_FD].data.stream = (uv_stream_t *)&ready_pipe;

    /* A program on trial has READY_MS to say that it works. */
    uv_process_options_t o = { .exit_cb = on_ended, .file = at_install_path(), .args = argv, .stdio_count = READY_FD + 1, .stdio = stdio };
    int                  r = uv_spawn(&loop, &process, &o);
    if (r != 0) {
        at_log("cannot start %s: %s", at_install_path(), uv_strerror(r));
        on_ended(&process, 1, 0);
    } else {
        uv_read_start((uv_stream_t *)&ready_pipe, on_room, on_ready);
        if (on_trial) {
            uv_timer_start(&trial_timer, on_trial_timeout, READY_MS, 0);
        }
    }

    uv_run(&loop, UV_RUN_DEFAULT);
}

/**
 * Keeps the program running, through upgrades.
 * @param argv  its arguments
 * @return      the exit status
 */
static int keep(char **argv) {
    uv_loop_init(&loop);
    uv_timer_init(&loop, &trial_timer);
    uv_os_setenv(VARIABLE, at_keeper_process());

    /* Signals are passed on to the program. */
    uv_signal_init(&loop, &interrupt);
    uv_signal_init(&loop, &terminate);
    uv_signal_start(&interrupt, on_signal, SIGINT);
    uv_signal_start(&terminate, on_signal, SIGTERM);
    uv_unref((uv_handle_t *)&interrupt); /* only the program keeps the loop going */
    uv_unref((uv_handle_t *)&terminate);

    put_new();
    on_trial = 1;
    for (;;) {
        run_program(argv);
        if (stopping) {
            return exit_status;
        }

        /* A new program that ended before it said that it works is
         * replaced by the old one, which then runs again. */
        if (on_trial) {
            put_old_back();
            on_trial = 0;
            continue;
        }

        /* A program that ends for an upgrade is followed by the new one,
         * on trial; any other end is the keeper's too. */
        if (exit_status != AT_EXIT_UPGRADE) {
            return exit_status;
        }
        put_new();
        on_trial = 1;
    }
}

/**
 * Looks after a part that has ended: if it is to be upgraded, this starts the
 * new program, and returns when that has ended.
 * @param status  the part's exit status
 * @param argv    the arguments that Atlas was started with
 * @return        the exit status
 */
int at_keeper_run(int status, char **argv) {
    if (status != AT_EXIT_UPGRADE || getenv(VARIABLE)) {
        return status; /* the keeper that has started us does the rest */
    }
    return keep(argv);
}
