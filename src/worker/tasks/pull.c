#include "worker/tasks/pull.h"

#include "core/util.h"
#include "worker/tasks/launch.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Called when a pull has ended: creates the container, unless it failed.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the task
 */
static void on_pulled(int outcome, const char *error, void *ctx) {
    at_worker_task *t = ctx;
    if (at_launch_stop_wanted(t)) {
        return;
    }
    if (outcome != AT_RUNTIME_OK) {
        at_launch_fail(t, error);
        return;
    }
    t->pulled = 1;
    at_launch_create(t);
}

/**
 * Pulls a task's image.
 * @param t      the task
 * @param login  the login for its registry, or NULL
 */
static void pull(at_worker_task *t, const at_login *login) {
    at_log("pulling %s%s%s", t->spec.image, login ? ", logged in as " : "", login ? login->username : "");
    at_runtime_get()->pull(t->spec.image, login, on_pulled, t);
}

/**
 * Asks the master for the login that the image of a task takes. If we are
 * disconnected, we ask again once we are back.
 * @param t  the task
 */
void at_pull_ask_login(at_worker_task *t) {
    static uint64_t last;
    at_task_ref     ref = { t->owner, t->id };
    at_buf          b   = { 0 };
    t->login_id         = ++last;
    if (at_encode_task_ref(&b, &ref) == AT_OK) {
        at_client_send(at_worker_client(), AT_MSG_LOGIN_GET, t->login_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Asks again for the logins that tasks wait for, after a reconnect.
 */
void at_pull_ask_again(void) {
    for (at_worker_task *t = at_tasks_first(); t; t = t->next) {
        if (!t->login_id) {
            continue;
        }
        at_pull_ask_login(t);
    }
}

/**
 * Handles the master's answer with a login: pulls the image.
 * @param f  the message
 */
void at_pull_login(const at_frame *f) {
    at_arena        arena = { 0 };
    at_login        m;
    at_worker_task *t = at_tasks_first();

    /* The task that asked for it, with the ID of this answer. */
    while (t && (!t->login_id || t->login_id != f->request_id)) {
        t = t->next;
    }
    if (t && at_decode_login(&arena, f->data, f->len, &m) == AT_OK) {
        t->login_id = 0;
        if (!at_launch_stop_wanted(t)) {
            pull(t, *m.username ? &m : NULL);
        }
    }
    at_arena_free(&arena);
}

/**
 * Called when the container system has tried a login: tells the master.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the ID of the master's question
 */
static void on_login_checked(int outcome, const char *error, void *ctx) {
    at_buf           b = { 0 };
    at_master_result m = { outcome == AT_RUNTIME_OK, outcome == AT_RUNTIME_OK ? "" : error };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_client_send(at_worker_client(), AT_MSG_LOGIN_CHECKED, (uint64_t)(uintptr_t)ctx, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the master's question whether a login works.
 * @param f  the message
 */
void at_pull_check_login(const at_frame *f) {
    at_arena arena = { 0 };
    at_login m;
    if (at_decode_login(&arena, f->data, f->len, &m) == AT_OK) {
        at_runtime_get()->check_login(&m, on_login_checked, (void *)(uintptr_t)f->request_id);
    }
    at_arena_free(&arena);
}
