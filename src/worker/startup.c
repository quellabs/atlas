#include "worker/startup.h"

#include "core/util.h"
#include "worker/masters.h"
#include "worker/tasks/poll.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <string.h>
#include <uv.h>
#include <yyjson.h>

static uv_timer_t start_timer;

static void retry_start(void);

/**
 * Takes over a container that a previous run left behind, unless Docker's list
 * lacks a valid task or a state for it, or that task is known already.
 * @param c  an entry of Docker's list
 * @return   nonzero if it was taken over
 */
static int adopt(yyjson_val *c) {
    const char *owner = at_poll_label(c, "atlas.owner"), *id = at_poll_label(c, "atlas.task");
    const char *state = yyjson_get_str(yyjson_obj_get(c, "State"));
    if (!at_id_valid(owner) || !at_id_valid(id) || !state || at_tasks_find(owner, id)) {
        return 0;
    }

    /* If it has exited, the first poll finds out how. Until then a master
     * that asks for our tasks waits: see at_masters_checked. */
    at_worker_task *t = at_tasks_add(owner, id);
    t->state          = strcmp(state, "created") == 0 ? AT_TASK_STARTING : AT_TASK_RUNNING;
    t->unchecked      = t->state == AT_TASK_RUNNING;
    t->health         = at_poll_health(c);
    at_tasks_set_container(t, yyjson_get_str(yyjson_obj_get(c, "Id")));

    const char *record = at_poll_label(c, "atlas.record");
    if (record) {
        size_t size = strlen(record) + 1;
        t->record   = memcpy(at_xcalloc(1, size), record, size);
    }
    return 1;
}

/**
 * Called with the containers a previous run left behind: takes them over,
 * then connects to the master and starts the poll.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_adopt(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    const at_worker_settings *s   = at_worker_settings_get();
    yyjson_doc               *doc = at_poll_read_list(status, body, len);
    if (!doc) {
        retry_start();
        return;
    }

    size_t      i, n, adopted = 0;
    yyjson_val *c;
    yyjson_arr_foreach(yyjson_doc_get_root(doc), i, n, c) {
        adopted += (size_t)adopt(c);
    }
    yyjson_doc_free(doc);
    at_log("node %s: %u.%03u CPUs, %llu MiB, %zu existing containers", s->node, (unsigned)(s->total.cpu_milli / 1000),
           (unsigned)(s->total.cpu_milli % 1000), (unsigned long long)(s->total.memory >> 20), adopted);

    at_masters_start();
    at_poll_count();
    at_poll_start();
}

/**
 * Notes what this machine has, where --cpu and --memory did not say, and goes
 * on to take over the containers that a previous run left behind.
 * @param root    what Docker knows about this machine
 * @param cpus    how many CPUs it has
 * @param memory  how much memory, in bytes
 */
static void use_info(yyjson_val *root, uint64_t cpus, uint64_t memory) {
    at_worker_settings *s = at_worker_settings_get();
    if (!s->total.cpu_milli) {
        s->total.cpu_milli = (uint32_t)cpus * 1000;
    }
    if (!s->total.memory) {
        s->total.memory = memory;
    }

    at_worker_copy_id(s->os, yyjson_get_str(yyjson_obj_get(root, "OSType")));
    at_worker_copy_id(s->arch, yyjson_get_str(yyjson_obj_get(root, "Architecture")));

    /* Docker's /info says so, on every operating system that it runs on. */
    const char *system = yyjson_get_str(yyjson_obj_get(root, "OperatingSystem"));
    s->desktop         = system && strcmp(system, "Docker Desktop") == 0;
    at_poll_list(on_adopt);
}

/**
 * Called with what Docker knows about this machine.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_info(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    yyjson_doc *doc    = status == 200 ? yyjson_read(body, len, 0) : NULL;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    uint64_t    cpus   = yyjson_get_uint(yyjson_obj_get(root, "NCPU"));
    uint64_t    memory = yyjson_get_uint(yyjson_obj_get(root, "MemTotal"));

    if (!cpus || !memory) {
        at_poll_docker_away();
        retry_start();
    } else {
        use_info(root, cpus, memory);
    }
    yyjson_doc_free(doc);
}

/**
 * Starts learning about this machine from Docker.
 * @param timer  the timer
 */
static void on_start(uv_timer_t *timer) {
    (void)timer;
    at_docker_request(at_worker_docker(), "GET", "/info", NULL, AT_DOCKER_MS, 0, on_info, NULL);
}

/**
 * Tries again later, because Docker is not available yet.
 */
static void retry_start(void) {
    uv_timer_start(&start_timer, on_start, AT_POLL_MS, 0);
}

/**
 * Begins by asking Docker about this machine, once the loop runs.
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
