#include "worker/tasks/launch.h"

#include "atlas/state.h"
#include "core/util.h"
#include "worker/label.h"
#include "worker/tasks/pull.h"
#include "worker/tasks/stop.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

/**
 * Gives up on starting a task, and removes its container.
 * @param t        the task
 * @param message  the reason
 */
void at_launch_fail(at_worker_task *t, const char *message) {
    at_tasks_set_state(t, AT_TASK_FAILED, -1, message);
    at_tasks_discard(t);
}

/**
 * Checks whether a task was stopped while it was starting, and if so gives up
 * on it.
 * @param t  the task
 * @return   nonzero if it was stopped
 */
int at_launch_stop_wanted(at_worker_task *t) {
    if (t->stop) {
        at_launch_fail(t, "stopped before it started");
    }
    return t->stop;
}

/**
 * Called when the container system has started a container. One that was to
 * stop meanwhile is stopped now.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the task
 */
static void on_started(int outcome, const char *error, void *ctx) {
    at_worker_task *t = ctx;
    if (outcome != AT_RUNTIME_OK) {
        at_launch_fail(t, error);
        return;
    }

    at_tasks_set_state(t, AT_TASK_RUNNING, 0, "");
    at_tasks_idle(t);
    if (t->stop) {
        at_stop_task(t);
    }
}

/**
 * Called when the container system has created a container, or could not.
 * Starts it, or pulls the image if that was missing.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the task
 */
static void on_created(int outcome, const char *error, void *ctx) {
    at_worker_task *t = ctx;
    if (at_launch_stop_wanted(t)) {
        return;
    }

    if (outcome == AT_RUNTIME_OK) {
        at_runtime_get()->start(at_tasks_container(t), on_started, t);
        return;
    }
    if (outcome == AT_RUNTIME_NO_IMAGE && !t->pulled) {
        at_pull_ask_login(t);
        return;
    }
    at_launch_fail(t, outcome == AT_RUNTIME_NO_IMAGE ? "the image is missing" : error);
}

/**
 * Checks whether a file or directory exists, where the container system would
 * not. Docker Engine refuses a bind mount whose source is not there; Docker
 * Desktop, on any operating system, creates a directory instead. Otherwise
 * only the system is asked, as a worker in a container cannot see the paths
 * of its machine.
 * @param path  its path
 * @return      nonzero if it does, or if the container system will check it
 */
static int path_exists(const char *path) {
    if (!at_worker_settings_get()->makes_paths) {
        return 1;
    }

    uv_fs_t req;
    int     r = uv_fs_stat(NULL, &req, path, NULL);
    uv_fs_req_cleanup(&req);
    return r == 0;
}

/**
 * Finds the paths on this machine of the volumes that a task needs.
 * @param s        the task
 * @param sources  set to the path of each of its mounts
 * @param error    set to what is wrong, if anything
 * @param size     its size
 * @return         nonzero if this node has them all
 */
static int find_volumes(const at_task *s, const char **sources, char *error, size_t size) {
    for (uint32_t i = 0; i < s->nmounts; i++) {
        sources[i] = at_worker_volume(s->mounts[i].volume);
        if (!sources[i]) {
            snprintf(error, size, "this node has no volume %s", s->mounts[i].volume);
            return 0;
        }

        if (!path_exists(sources[i])) {
            snprintf(error, size, "volume %s: %s does not exist", s->mounts[i].volume, sources[i]);
            return 0;
        }
    }
    return 1;
}

/**
 * Creates a task's container, the first step in starting it.
 * @param t  the task
 */
void at_launch_create(at_worker_task *t) {
    const at_worker_settings *w       = at_worker_settings_get();
    const char              **sources = at_xcalloc(t->spec.nmounts + 1, sizeof *sources);
    char                      error[512];
    t->busy = 1;
    if (!find_volumes(&t->spec, sources, error, sizeof error)) {
        free(sources);
        at_launch_fail(t, error);
        return;
    }

    /* The labels let a later run of the worker find it, and take it over. */
    at_runtime_spec s = { t->name, at_worker_cluster(), w->node, t->owner, t->id, t->record, &t->spec, sources, w->dns, w->ndns };
    at_runtime_get()->create(&s, on_created, t);
    free(sources);
}

/**
 * Handles the master's request to start a task. Does nothing if the task is
 * already known, unless it was created but never started.
 * @param f  the message
 */
void at_launch_message(const at_frame *f) {
    at_arena      arena = { 0 };
    at_task_proof m;
    if (at_decode_task_proof(&arena, f->data, f->len, &m) != AT_OK) {
        at_log("ignoring a bad start message");
        at_arena_free(&arena);
        return;
    }

    at_worker_task *t = at_tasks_find(m.start.owner, m.start.task.id);
    if (!t) {
        t = at_tasks_add(m.start.owner, m.start.task.id);
    }
    if (t->state == AT_TASK_CLAIMED || t->busy || at_task_final(t->state) || t->state == AT_TASK_RUNNING) {
        at_arena_free(&arena); /* already handled; our report says where it is */
        return;
    }

    /* New, or created by a previous run of this worker but never started. */
    at_arena_free(&t->arena);
    t->arena = arena;
    t->spec  = m.start.task;
    free(t->record);
    t->record = at_label_write(&m);
    if (!t->state) {
        t->state = AT_TASK_CLAIMED;
    }

    at_tasks_set_state(t, AT_TASK_STARTING, 0, "");
    at_launch_create(t);
}
