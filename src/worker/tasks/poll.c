#include "worker/tasks/poll.h"

#include "atlas/state.h"
#include "core/util.h"
#include "worker/masters.h"
#include "worker/tasks/stop.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

static uv_timer_t poll_timer;
static int        polling;
static uint64_t   poll_started;
static int        runtime_down; /* the last time we asked, the container system did not answer */

/**
 * Called with how a container that is no longer running ended: records it.
 * @param end  how it ended, or NULL if that cannot be known now
 * @param ctx  the task
 */
static void on_inspected(const at_runtime_end *end, void *ctx) {
    at_worker_task *t = ctx;
    at_tasks_idle(t);
    if (!end) {
        return; /* the poll tries again */
    }

    /* One that is being removed is no end of its task: the next poll finds it
     * gone. */
    if (end->state == AT_CONTAINER_REMOVING) {
        return;
    }
    if (end->state != AT_CONTAINER_RUNNING) {
        at_tasks_set_state(t, AT_TASK_EXITED, end->exit_code, end->out_of_memory ? "out of memory" : "");
    }

    /* The container system has told how it is now. */
    t->unchecked = 0;
    at_masters_checked();
}

/**
 * Called when the container system has removed the container of a task that
 * has ended: the task is forgotten. If that failed, the poll tries again.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the task
 */
static void on_removed(int outcome, const char *error, void *ctx) {
    at_worker_task *t = ctx;
    (void)error;
    if (outcome == AT_RUNTIME_OK) {
        at_tasks_remove(t);
        return;
    }
    at_tasks_idle(t);
}

/**
 * Handles a task that has ended. Its container goes: at once if it still runs,
 * and otherwise once the master has recorded how the task ended and the
 * container has been kept for long enough. Then the task is forgotten.
 * @param t        the task
 * @param gone     nonzero if it has no container
 * @param running  nonzero if its container runs
 */
static void check_ended(at_worker_task *t, int gone, int running) {
    if (running) {
        at_tasks_discard(t);
        return;
    }
    if (t->forgotten && gone) {
        at_tasks_remove(t);
        return;
    }

    /* Kept for long enough, with its output. */
    if (t->forgotten && uv_now(at_worker_loop()) >= t->forget_at) {
        t->busy = 1;
        at_runtime_get()->remove(at_tasks_container(t), 0, on_removed, t);
    }
}

/**
 * Compares a task with its container, and does what is needed. May free the
 * task.
 * @param t          the task
 * @param container  the container's state, an at_container_state
 */
static void check_task(at_worker_task *t, int container) {
    int gone    = container == AT_CONTAINER_GONE;
    int running = container == AT_CONTAINER_RUNNING;
    if (at_task_final(t->state)) {
        check_ended(t, gone, running);
        return;
    }

    /* A running task without a container is lost; if the container has
     * stopped, the system is asked how; and one that is to stop is stopped. One
     * that is being removed is soon gone: the next poll sees that. */
    if (t->state != AT_TASK_RUNNING || container == AT_CONTAINER_REMOVING) {
        return;
    }

    if (gone) {
        t->unchecked = 0;
        at_tasks_set_state(t, AT_TASK_LOST, -1, "the container was removed");
        return;
    }
    if (!running) {
        t->busy = 1;
        at_runtime_get()->inspect(at_tasks_container(t), on_inspected, t);
        return;
    }

    /* It runs, as the container system says. */
    t->unchecked = 0;
    if (t->stop) {
        at_stop_task(t);
    }
}

/**
 * Notes that the container system did not answer, and says so the first time.
 */
void at_poll_runtime_away(void) {
    if (!runtime_down) {
        at_log("cannot reach %s; retrying", at_runtime_get()->name);
    }
    runtime_down = 1;
}

/**
 * Notes whether the container system gave its list of containers: says so
 * when it goes away, and when it comes back.
 * @param ok  nonzero if it did
 */
void at_poll_listed(int ok) {
    if (!ok && !runtime_down) {
        at_log("cannot list containers; is %s running?", at_runtime_get()->name);
    } else if (ok && runtime_down) {
        at_log("%s is back", at_runtime_get()->name);
    }
    runtime_down = !ok;
}

/**
 * Tells the session how many Atlas containers this node has, for when the
 * masters have been lost: see docs/recovery.md.
 */
void at_poll_count(void) {
    at_client_set_containers(at_worker_client(), (uint32_t)at_tasks_count());
}

/**
 * Finds a task's container in the list, and notes its ID and, if it runs,
 * how its health check went.
 * @param list  the containers
 * @param n     how many
 * @param t     the task
 * @return      the container's state, an at_container_state
 */
static int container_state(const at_runtime_container *list, size_t n, at_worker_task *t) {
    int state = AT_CONTAINER_GONE;
    for (size_t i = 0; i < n; i++) {
        const at_runtime_container *c = &list[i];
        if (!c->owner || !c->task || strcmp(c->owner, t->owner) != 0 || strcmp(c->task, t->id) != 0) {
            continue;
        }

        at_tasks_set_container(t, c->id);
        state = c->state;
        if (state == AT_CONTAINER_RUNNING) {
            at_tasks_set_health(t, c->health);
        }
    }
    return state;
}

/**
 * Called with the containers of this node: checks every task against them.
 * @param list  the containers
 * @param n     how many
 * @param ok    nonzero if the container system gave them
 * @param ctx   not used
 */
static void on_list(const at_runtime_container *list, size_t n, int ok, void *ctx) {
    (void)ctx;
    polling = 0;
    at_poll_listed(ok);
    if (!ok) {
        return;
    }

    /* A task that is busy, or has changed since the list was asked for, waits
     * for the next poll. */
    for (at_worker_task *t = at_tasks_first(), *next; t; t = next) {
        next = t->next; /* check_task may free t */
        if (t->busy || t->settled_at >= poll_started) {
            continue;
        }
        check_task(t, container_state(list, n, t));
    }
    at_poll_count();
    at_masters_checked();
}

/**
 * Asks the container system for this node's containers.
 * @param cb  called with the list
 */
void at_poll_list(at_runtime_list_cb cb) {
    at_runtime_get()->list(at_worker_cluster(), at_worker_settings_get()->node, cb, NULL);
}

/**
 * Starts a check of all containers, unless one is still under way.
 * @param timer  the timer
 */
static void on_poll(uv_timer_t *timer) {
    (void)timer;
    if (polling) {
        return;
    }
    polling      = 1;
    poll_started = uv_hrtime();
    at_poll_list(on_list);
}

/**
 * Prepares the timer, before the loop runs.
 */
void at_poll_init(void) {
    uv_timer_init(at_worker_loop(), &poll_timer);
}

/**
 * Starts comparing containers with tasks, every two seconds.
 */
void at_poll_start(void) {
    uv_timer_start(&poll_timer, on_poll, AT_POLL_MS, AT_POLL_MS);
}

/**
 * Stops it, once the loop has ended.
 */
void at_poll_close(void) {
    uv_close((uv_handle_t *)&poll_timer, NULL);
}
