#include "upgrade/install.h"

#include "cli/files.h"
#include "core/util.h"

#include "atlas/session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define RECORD_MAX 4096
#define TRY_MS     10000

static char            path[1024]; /* of the program, as it was when it was started */
static at_program_file self;
static at_arena        memory;
static at_program      record;
static int             has_record; /* of the program that is running */
static int             restarting;

/* ---- what is there ---- */

/**
 * Makes the name of a file next to the program.
 * @param suffix  what to add to the program's
 * @return        the path, to be freed
 */
char *at_install_file(const char *suffix) {
    size_t size = strlen(path) + strlen(suffix) + 1;
    char  *out  = at_xcalloc(1, size);
    snprintf(out, size, "%s%s", path, suffix);
    return out;
}

/**
 * Reads what the leader said of a program.
 * @param suffix  of the file it is in
 * @param arena   owns it
 * @param p       set to it
 * @return        nonzero if there is such a file
 */
static int read_record(const char *suffix, at_arena *arena, at_program *p) {
    size_t len  = 0;
    char  *file = at_install_file(suffix), *data = at_read_file(file, RECORD_MAX, &len);
    int    ok = data && at_decode_program(arena, data, len, p) == AT_OK;

    /* The signature points into the data, which is freed below: it gets a
     * copy of its own. */
    if (!ok) {
        memset(p, 0, sizeof *p);
    } else {
        uint8_t *copy = at_xcalloc(1, p->signature_len + 1);
        memcpy(copy, p->signature, p->signature_len);
        p->signature = copy;
    }

    free(data);
    free(file);
    return ok;
}

/**
 * Finds out which program is running, and lets the masters know.
 */
void at_install_start(void) {
    size_t size = sizeof path;
    if (uv_exepath(path, &size) != 0 || !at_program_read(&self, path)) {
        at_log("warning: cannot read the program itself, so it cannot be upgraded");
        at_program_describe(&self);
    }

    has_record = read_record(".upgrade", &memory, &record) && memcmp(record.hash, self.info.hash, AT_HASH) == 0;
    if (has_record) {
        self.info.made = record.made;
    }
    at_session_identify(&self.info);
}

/**
 * Tells where the program is.
 * @return  its path
 */
const char *at_install_path(void) {
    return path;
}

/**
 * Tells which program is running.
 * @return  the program
 */
const at_program *at_install_self(void) {
    return &self.info;
}

/**
 * Tells what the leader said of the program that is running.
 * @return  that, with the signature; or NULL if it was not installed that way
 */
const at_program *at_install_record(void) {
    return has_record ? &record : NULL;
}

/**
 * Checks whether a program has been tried here, and did not work.
 * @param p  the program
 * @return   nonzero if so
 */
int at_install_refused(const at_program *p) {
    at_arena   arena = { 0 };
    at_program old   = { 0 };
    int        bad   = read_record(".refused", &arena, &old) && old.made == p->made && memcmp(old.hash, p->hash, AT_HASH) == 0;
    free((uint8_t *)(uintptr_t)old.signature);
    at_arena_free(&arena);
    return bad;
}

/**
 * Checks whether a program is in place already: another part of Atlas on this
 * machine may have been upgraded.
 * @param p  the program
 * @return   nonzero if so
 */
int at_install_present(const at_program *p) {
    at_program_file there;
    return at_program_read(&there, path) && memcmp(there.info.hash, p->hash, AT_HASH) == 0;
}

/* ---- replacing it ---- */

/* A run of the new program. */
typedef struct {
    uv_process_t process;
    uv_timer_t   timer;
    int64_t      status;
} trial;

/**
 * Called when the new program has ended.
 * @param p       its process
 * @param status  its exit status
 * @param sig     the signal that ended it, or 0
 */
static void on_trial_exit(uv_process_t *p, int64_t status, int sig) {
    trial *t  = p->data;
    t->status = sig ? -1 : status;
    uv_close((uv_handle_t *)p, NULL);
    uv_close((uv_handle_t *)&t->timer, NULL);
}

/**
 * Called when the new program takes too long.
 * @param timer  the timer
 */
static void on_trial_timeout(uv_timer_t *timer) {
    trial *t = timer->data;
    uv_process_kill(&t->process, SIGKILL);
}

/**
 * Makes a program's file one that can be run, and checks that this machine
 * can: it may be for another kind, or lack a library.
 * @param file  the file
 * @return      nonzero if it can
 */
int at_install_make_runnable(const char *file) {
    uv_fs_t              req;
    uv_loop_t            loop;
    trial                t      = { .status = -1 };
    char                 word[] = "version";
    char                *args[] = { (char *)(uintptr_t)file, word, NULL };
    uv_process_options_t o      = { .exit_cb = on_trial_exit, .file = file, .args = args };

    uv_fs_chmod(NULL, &req, file, 0755, NULL);
    uv_fs_req_cleanup(&req);

    /* Run it once, on a loop of its own, and kill it if it takes too long;
     * it works if it ends well. */
    uv_loop_init(&loop);
    uv_timer_init(&loop, &t.timer);
    t.process.data = t.timer.data = &t;
    if (uv_spawn(&loop, &t.process, &o) == 0) {
        uv_timer_start(&t.timer, on_trial_timeout, TRY_MS, 0);
    } else {
        uv_close((uv_handle_t *)&t.process, NULL);
        uv_close((uv_handle_t *)&t.timer, NULL);
    }

    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
    return t.status == 0;
}

/**
 * Saves what the leader said of a program.
 * @param suffix  of the file to save it in
 * @param p       the program
 * @return        nonzero on success
 */
static int write_record(const char *suffix, const at_program *p) {
    at_buf b    = { 0 };
    char  *file = at_install_file(suffix);
    int    ok   = at_encode_program(&b, p) == AT_OK && at_replace_file(file, (const char *)b.data, b.len, AT_PUBLIC);
    at_buf_free(&b);
    free(file);
    return ok;
}

/**
 * Remembers what the leader said of the program that will be running.
 * @param p  the program
 * @return   nonzero on success
 */
int at_install_remember(const at_program *p) {
    /* If the new program does not work, the old one needs its own again:
     * without it, an older program would be accepted here. */
    int replaces = has_record && memcmp(p->hash, record.hash, AT_HASH) != 0;
    return (!replaces || write_record(".upgrade.old", &record)) && write_record(".upgrade", p);
}

/**
 * Remembers that the new program did not work, so that it is not tried again;
 * and that the old one is there instead.
 */
void at_install_refuse(void) {
    static const char *const moves[][2] = {
        { ".upgrade",     ".refused" },
        { ".upgrade.old", ".upgrade" }
    };
    for (size_t i = 0; i < 2; i++) {
        uv_fs_t req;
        char   *from = at_install_file(moves[i][0]), *to = at_install_file(moves[i][1]);
        uv_fs_rename(NULL, &req, from, to, NULL);
        uv_fs_req_cleanup(&req);
        free(from);
        free(to);
    }
}

/**
 * Says that this part is to be started again, as the new program.
 */
void at_install_restart(void) {
    restarting = 1;
}

/**
 * Chooses the exit status of a part.
 * @param status  what it would be
 * @return        what it is
 */
int at_install_status(int status) {
    return restarting ? AT_EXIT_UPGRADE : status;
}
