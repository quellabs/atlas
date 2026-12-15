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
static int        docker_down; /* the last time we asked, Docker did not answer */

/**
 * Called with the details of a container that is no longer running: records
 * how it ended.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_inspected(int status, const char *body, size_t len, void *ctx) {
    at_worker_task *t = ctx;
    at_tasks_idle(t);
    if (status != 200) {
        return; /* the poll tries again */
    }

    /* One that is being removed is no end of its task: the next poll finds it
     * gone. */
    yyjson_doc *doc   = yyjson_read(body, len, 0);
    yyjson_val *state = yyjson_obj_get(yyjson_doc_get_root(doc), "State");
    if (at_container_state(yyjson_get_str(yyjson_obj_get(state, "Status"))) == AT_CONTAINER_REMOVING) {
        yyjson_doc_free(doc);
        return;
    }

    if (state && !yyjson_get_bool(yyjson_obj_get(state, "Running"))) {
        int oom = yyjson_get_bool(yyjson_obj_get(state, "OOMKilled"));
        at_tasks_set_state(t, AT_TASK_EXITED, yyjson_get_int(yyjson_obj_get(state, "ExitCode")), oom ? "out of memory" : "");
    }
    yyjson_doc_free(doc);

    /* Docker has told how it is now. */
    t->unchecked = 0;
    at_masters_checked();
}

/**
 * Called when Docker has removed the container of a task that has ended: the
 * task is forgotten. If that failed, the poll tries again.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_removed(int status, const char *body, size_t len, void *ctx) {
    (void)body;
    (void)len;
    at_worker_task *t = ctx;
    if (status == 204 || status == 404) {
        at_tasks_remove(t);
        return;
    }
    at_tasks_idle(t);
}

/**
 * Looks up a label of a container.
 * @param container  an entry of Docker's list
 * @param key        the label's name
 * @return           the value, or NULL
 */
const char *at_poll_label(yyjson_val *container, const char *key) {
    return yyjson_get_str(yyjson_obj_get(yyjson_obj_get(container, "Labels"), key));
}

/**
 * Tells how a container's health check went.
 * @param container  an entry of Docker's list
 * @return           an at_health
 */
uint8_t at_poll_health(yyjson_val *container) {
    if (!at_poll_label(container, "atlas.check")) {
        return AT_HEALTH_UNCHECKED;
    }

    /* For instance "Up 2 hours (healthy)". */
    const char *text = yyjson_get_str(yyjson_obj_get(container, "Status"));
    if (text && strstr(text, "(healthy)")) {
        return AT_HEALTH_GOOD;
    }
    return text && strstr(text, "(unhealthy)") ? AT_HEALTH_BAD : AT_HEALTH_UNKNOWN;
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
    if (t->forgotten && uv_now(at_worker_loop()) >= t->forget_at) {
        at_tasks_request(t, "DELETE", "?v=1", AT_DOCKER_MS, on_removed);
    }
}

/**
 * Compares a task with its container, and does what is needed. May free the
 * task.
 * @param t      the task
 * @param state  the container's state according to Docker, or NULL if there
 *               is none
 */
static void check_task(at_worker_task *t, const char *state) {
    int container = at_container_state(state);
    int gone      = container == AT_CONTAINER_GONE;
    int running   = container == AT_CONTAINER_RUNNING;
    if (at_task_final(t->state)) {
        check_ended(t, gone, running);
        return;
    }

    /* A running task without a container is lost; if the container has
     * stopped, Docker is asked how; and one that is to stop is stopped. One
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
        at_tasks_request(t, "GET", "/json", AT_DOCKER_MS, on_inspected);
        return;
    }

    /* It runs, as Docker says. */
    t->unchecked = 0;
    if (t->stop) {
        at_stop_task(t);
    }
}

/**
 * Notes that Docker did not answer, and says so the first time.
 */
void at_poll_docker_away(void) {
    if (!docker_down) {
        at_log("cannot reach Docker; retrying");
    }
    docker_down = 1;
}

/**
 * Reads Docker's list of containers. Logs when Docker goes away and comes
 * back.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @return        the list, to be freed, or NULL if Docker did not give one
 */
yyjson_doc *at_poll_read_list(int status, const char *body, size_t len) {
    yyjson_doc *doc = status == 200 ? yyjson_read(body, len, 0) : NULL;
    if (!yyjson_is_arr(yyjson_doc_get_root(doc))) {
        yyjson_doc_free(doc);
        doc = NULL;
    }

    /* Say so when Docker goes away, and when it comes back. */
    if (!doc && !docker_down) {
        at_log("cannot list containers; is Docker running?");
    } else if (doc && docker_down) {
        at_log("Docker is back");
    }
    docker_down = !doc;
    return doc;
}

/**
 * Tells the session how many Atlas containers this node has, for when the
 * masters have been lost: see docs/recovery.md.
 */
void at_poll_count(void) {
    at_client_set_containers(at_worker_client(), (uint32_t)at_tasks_count());
}

/**
 * Finds a task's container in Docker's list, by its labels, and notes its ID
 * and, if it runs, how its health check went.
 * @param list  Docker's list of containers
 * @param t     the task
 * @return      the container's state according to Docker, or NULL if there is
 *              none
 */
static const char *container_state(yyjson_val *list, at_worker_task *t) {
    const char *state = NULL;
    size_t      i, n;
    yyjson_val *c;
    yyjson_arr_foreach(list, i, n, c) {
        const char *owner = at_poll_label(c, "atlas.owner"), *id = at_poll_label(c, "atlas.task");
        if (!owner || !id || strcmp(owner, t->owner) != 0 || strcmp(id, t->id) != 0) {
            continue;
        }

        at_tasks_set_container(t, yyjson_get_str(yyjson_obj_get(c, "Id")));
        state = yyjson_get_str(yyjson_obj_get(c, "State"));
        if (state && strcmp(state, "running") == 0) {
            at_tasks_set_health(t, at_poll_health(c));
        }
    }
    return state;
}

/**
 * Called with the containers Docker has: checks every task against them.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_list(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    polling         = 0;
    yyjson_doc *doc = at_poll_read_list(status, body, len);
    if (!doc) {
        return;
    }

    /* A task that is busy, or has changed since the list was asked for, waits
     * for the next poll. */
    for (at_worker_task *t = at_tasks_first(), *next; t; t = next) {
        next = t->next; /* check_task may free t */
        if (t->busy || t->settled_at >= poll_started) {
            continue;
        }
        check_task(t, container_state(yyjson_doc_get_root(doc), t));
    }
    yyjson_doc_free(doc);
    at_poll_count();
    at_masters_checked();
}

/**
 * Asks Docker for this node's containers.
 * @param cb  called with the list
 */
void at_poll_list(at_docker_cb cb) {
    char filter[256];
    snprintf(filter, sizeof filter, "{\"label\":[\"atlas.cluster=%s\",\"atlas.node=%s\"]}", at_worker_cluster(), at_worker_settings_get()->node);
    char *encoded = at_docker_encode(filter);
    char  path[1024];
    snprintf(path, sizeof path, "/containers/json?all=1&filters=%s", encoded);
    free(encoded);
    at_docker_request(at_worker_docker(), "GET", path, NULL, AT_DOCKER_MS, 0, cb, NULL);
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
