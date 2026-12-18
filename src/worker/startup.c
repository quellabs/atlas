#include "worker/startup.h"

#include "core/util.h"
#include "worker/masters.h"
#include "worker/tasks/poll.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <string.h>
#include <uv.h>

static uv_timer_t start_timer;

static void retry_start(void);

/**
 * Takes over a container that a previous run left behind, unless the list
 * lacks a valid task for it, or that task is known already.
 * @param c  the container
 * @return   nonzero if it was taken over
 */
static int adopt(const at_runtime_container *c) {
    if (!at_id_valid(c->owner) || !at_id_valid(c->task) || c->state == AT_CONTAINER_GONE || at_tasks_find(c->owner, c->task)) {
        return 0;
    }

    /* If it has exited, the first poll finds out how. Until then a master
     * that asks for our tasks waits: see at_masters_checked. */
    at_worker_task *t = at_tasks_add(c->owner, c->task);
    t->state          = c->state == AT_CONTAINER_CREATED ? AT_TASK_STARTING : AT_TASK_RUNNING;
    t->unchecked      = t->state == AT_TASK_RUNNING;
    t->health         = c->health;
    at_tasks_set_container(t, c->id);

    /* What the task is, which a master that has lost it can take over. */
    if (c->record) {
        size_t size = strlen(c->record) + 1;
        t->record   = memcpy(at_xcalloc(1, size), c->record, size);
    }
    return 1;
}

/**
 * Called with the containers a previous run left behind: takes them over,
 * then connects to the master and starts the poll.
 * @param list  the containers
 * @param n     how many
 * @param ok    nonzero if the container system gave them
 * @param ctx   not used
 */
static void on_adopt(const at_runtime_container *list, size_t n, int ok, void *ctx) {
    (void)ctx;
    const at_worker_settings *s = at_worker_settings_get();
    at_poll_listed(ok);
    if (!ok) {
        retry_start();
        return;
    }

    size_t adopted = 0;
    for (size_t i = 0; i < n; i++) {
        adopted += (size_t)adopt(&list[i]);
    }
    at_log("node %s: %u.%03u CPUs, %llu MiB, %zu existing containers", s->node, (unsigned)(s->total.cpu_milli / 1000),
           (unsigned)(s->total.cpu_milli % 1000), (unsigned long long)(s->total.memory >> 20), adopted);

    at_masters_start();
    at_poll_count();
    at_poll_start();
}

/**
 * Called with what the container system knows about this machine: notes what
 * it has, where the settings did not say, and goes on to take over the
 * containers that a previous run left behind.
 * @param info  what it has, or NULL if the system cannot be reached
 * @param ctx   not used
 */
static void on_info(const at_runtime_info *info, void *ctx) {
    at_worker_settings *s = at_worker_settings_get();
    (void)ctx;
    if (!info) {
        at_poll_runtime_away();
        retry_start();
        return;
    }

    if (!s->total.cpu_milli) {
        s->total.cpu_milli = info->cpu_milli;
    }
    if (!s->total.memory) {
        s->total.memory = info->memory;
    }
    at_worker_copy_id(s->os, info->os);
    at_worker_copy_id(s->arch, info->arch);
    s->makes_paths = info->makes_paths;
    at_poll_list(on_adopt);
}

/**
 * Starts learning about this machine from the container system.
 * @param timer  the timer
 */
static void on_start(uv_timer_t *timer) {
    (void)timer;
    at_runtime_get()->info(on_info, NULL);
}

/**
 * Tries again later, because the container system is not available yet.
 */
static void retry_start(void) {
    uv_timer_start(&start_timer, on_start, AT_POLL_MS, 0);
}

/**
 * Begins by asking the container system about this machine, once the loop runs.
 */
void at_startup_begin(void) {
    uv_timer_init(at_worker_loop(), &start_timer);
    uv_timer_start(&start_timer, on_start, 0, 0);
}

/**
 * Stops trying, once the loop has ended.
 */
void at_startup_close(void) {
    uv_close((uv_handle_t *)&start_timer, NULL);
}
