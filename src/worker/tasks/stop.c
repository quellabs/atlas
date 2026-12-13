#include "worker/tasks/stop.h"

#include "atlas/state.h"
#include "worker/tasks/launch.h"
#include "worker/worker.h"

#include <uv.h>

/**
 * Called when Docker has tried to stop a container. The poll sees it exit, or
 * tries again.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_stopped(int status, const char *body, size_t len, void *ctx) {
    (void)status;
    (void)body;
    (void)len;
    at_tasks_idle(ctx);
}

/**
 * Stops a task. If a request is in progress for it, whoever handles that will
 * check for the stop.
 * @param t  the task
 */
void at_stop_task(at_worker_task *t) {
    if (t->busy || at_task_final(t->state)) {
        return;
    }
    if (t->state != AT_TASK_RUNNING) {
        at_launch_fail(t, "stopped before it started");
        return;
    }

    /* We may not know how long Docker will wait before it kills it. */
    at_tasks_request(t, "POST", "/stop", AT_MAX_STOP_MS + 30000, on_stopped);
}

/**
 * Stops a task, or forgets one that has ended.
 * @param type  AT_MSG_TASK_STOP or AT_MSG_TASK_FORGET
 * @param m     the task
 */
static void stop_or_forget(uint16_t type, const at_task_ref *m) {
    /* A task that we do not have cannot run: the master hears that it failed. */
    at_worker_task *t = at_tasks_find(m->owner, m->id);
    if (!t && type == AT_MSG_TASK_STOP) {
        at_task_status s = { *m, AT_TASK_FAILED, -1, "the worker does not have this task", AT_HEALTH_UNCHECKED };
        at_tasks_send_status(&s);
        return;
    }

    if (t && type == AT_MSG_TASK_STOP) {
        t->stop = 1;
        at_stop_task(t);
        return;
    }

    /* The container is removed once it has been kept for long enough. */
    if (t && at_task_final(t->state) && !t->forgotten) {
        t->forgotten = 1;
        t->forget_at = uv_now(at_worker_loop()) + at_worker_settings_get()->keep_ms;
    }
}

/**
 * Handles the master's requests to stop a task, and to forget one that has
 * ended.
 * @param f  the message
 */
void at_stop_message(const at_frame *f) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, f->data, f->len, &m) == AT_OK) {
        stop_or_forget(f->type, &m);
    }
    at_arena_free(&arena);
}
