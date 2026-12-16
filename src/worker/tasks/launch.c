#include "worker/tasks/launch.h"

#include "atlas/state.h"
#include "core/util.h"
#include "worker/docker/label.h"
#include "worker/tasks/pull.h"
#include "worker/tasks/stop.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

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
 * Gives up on starting a task because of what Docker answered.
 * @param t       the task
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 */
void at_launch_fail_docker(at_worker_task *t, int status, const char *body, size_t len) {
    char text[sizeof t->message];
    at_docker_error(status, body, len, text, sizeof text);
    at_launch_fail(t, text);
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
 * Called when Docker has started a container. One that was to stop meanwhile
 * is stopped now.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_started(int status, const char *body, size_t len, void *ctx) {
    at_worker_task *t = ctx;
    if (status != 204 && status != 304) {
        at_launch_fail_docker(t, status, body, len);
        return;
    }

    at_tasks_set_state(t, AT_TASK_RUNNING, 0, "");
    at_tasks_idle(t);
    if (t->stop) {
        at_stop_task(t);
    }
}

/**
 * Called when Docker has created a container, or could not. Starts it, or
 * pulls the image if that was missing.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_created(int status, const char *body, size_t len, void *ctx) {
    at_worker_task *t = ctx;
    if (at_launch_stop_wanted(t)) {
        return;
    }

    if (status == 201 || status == 409) {
        at_tasks_request(t, "POST", "/start", AT_DOCKER_MS, on_started); /* 409: it exists */
        return;
    }
    if (status == 404 && !t->pulled) {
        at_pull_ask_login(t);
        return;
    }
    at_launch_fail_docker(t, status, body, len);
}

/**
 * Checks whether a file or directory exists, where Docker would not. Docker
 * Engine refuses a bind mount whose source is not there; Docker Desktop, on
 * any operating system, creates a directory instead. Otherwise only Docker is
 * asked, as a worker in a container cannot see the paths of its machine.
 * @param path  its path
 * @return      nonzero if it does, or if Docker will check it
 */
static int path_exists(const char *path) {
    if (!at_worker_settings_get()->desktop) {
        return 1;
    }

    uv_fs_t req;
    int     r = uv_fs_stat(NULL, &req, path, NULL);
    uv_fs_req_cleanup(&req);
    return r == 0;
}

/**
 * Checks whether this node has the volumes that a task needs.
 * @param s      the task
 * @param error  set to what is wrong, if anything
 * @param size   its size
 * @return       nonzero if it has
 */
static int check_volumes(const at_task *s, char *error, size_t size) {
    for (uint32_t i = 0; i < s->nmounts; i++) {
        const char *path = at_worker_volume(s->mounts[i].volume);
        if (!path) {
            snprintf(error, size, "this node has no volume %s", s->mounts[i].volume);
            return 0;
        }

        if (!path_exists(path)) {
            snprintf(error, size, "volume %s: %s does not exist", s->mounts[i].volume, path);
            return 0;
        }
    }
    return 1;
}

/**
 * Describes the volumes a container is to have, and when Docker may kill it.
 * As mounts rather than "Binds": with those Docker would create a directory
 * that does not exist.
 * @param doc   the JSON document
 * @param root  the description of the container
 * @param host  its "HostConfig"
 * @param s     the task
 */
static void add_mounts(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_task *s) {
    yyjson_mut_val *mounts = yyjson_mut_obj_add_arr(doc, host, "Mounts");
    for (uint32_t i = 0; i < s->nmounts; i++) {
        yyjson_mut_val *m = yyjson_mut_arr_add_obj(doc, mounts);
        yyjson_mut_obj_add_str(doc, m, "Type", "bind");
        yyjson_mut_obj_add_str(doc, m, "Source", at_worker_volume(s->mounts[i].volume));
        yyjson_mut_obj_add_str(doc, m, "Target", s->mounts[i].path);
        yyjson_mut_obj_add_bool(doc, m, "ReadOnly", s->mounts[i].read_only);
    }

    /* Docker remembers this, so it also counts after the worker restarts. */
    uint32_t ms = s->stop_ms ? s->stop_ms : AT_DEFAULT_STOP_MS;
    yyjson_mut_obj_add_uint(doc, root, "StopTimeout", (ms + 999) / 1000);
}

/**
 * Describes a task's health check, if it has one. Docker carries it out, and
 * tells the outcome in its list of containers.
 * @param doc     the JSON document
 * @param root    the description of the container
 * @param labels  its "Labels"
 * @param s       the task
 */
static void add_check(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *labels, const at_task *s) {
    if (!s->ncheck) {
        return;
    }
    yyjson_mut_val *check = yyjson_mut_obj_add_obj(doc, root, "Healthcheck");
    yyjson_mut_val *test  = yyjson_mut_obj_add_arr(doc, check, "Test");
    yyjson_mut_arr_add_str(doc, test, "CMD");
    for (uint32_t i = 0; i < s->ncheck; i++) {
        yyjson_mut_arr_add_str(doc, test, s->check[i]);
    }

    /* In nanoseconds. At first it checks every second, so that a copy that
     * starts fast counts as healthy fast; before version 25 Docker ignores
     * that. */
    uint64_t second = 1000000000u;
    yyjson_mut_obj_add_uint(doc, check, "Interval", s->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "Timeout", s->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartPeriod", s->grace_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartInterval", second);
    yyjson_mut_obj_add_uint(doc, check, "Retries", 3);

    /* An image can have a check of its own, which is not ours to act on. */
    yyjson_mut_obj_add_str(doc, labels, "atlas.check", "1");
}

/**
 * Describes where a container looks up names.
 * @param doc   the JSON document
 * @param host  its "HostConfig"
 */
static void add_dns(yyjson_mut_doc *doc, yyjson_mut_val *host) {
    at_worker_settings *s = at_worker_settings_get();
    if (!s->ndns) {
        return;
    }
    yyjson_mut_obj_add_val(doc, host, "Dns", yyjson_mut_arr_with_str(doc, s->dns, s->ndns));

    /* If one is away, many programs wait for five seconds before they ask the
     * next one, each time (resolv.conf(5)). */
    yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, host, "DnsOptions"), "timeout:1");
}

/**
 * Describes the ports of a container: each is exposed, and bound to a port of
 * this machine. A port of the container may be bound to several.
 * @param doc   the JSON document
 * @param root  the description of the container
 * @param host  its "HostConfig"
 * @param s     the task
 */
static void add_ports(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_task *s) {
    yyjson_mut_val *exposed  = yyjson_mut_obj_add_obj(doc, root, "ExposedPorts");
    yyjson_mut_val *bindings = yyjson_mut_obj_add_obj(doc, host, "PortBindings");
    for (uint32_t i = 0; i < s->nports; i++) {
        char port[16], host_port[8];
        snprintf(port, sizeof port, "%u/%s", s->ports[i].container, s->ports[i].protocol == AT_UDP ? "udp" : "tcp");
        snprintf(host_port, sizeof host_port, "%u", s->ports[i].host);

        /* The first binding of a port also exposes it. */
        yyjson_mut_val *list = yyjson_mut_obj_get(bindings, port);
        if (!list) {
            list = yyjson_mut_arr(doc);
            yyjson_mut_obj_add(bindings, yyjson_mut_strcpy(doc, port), list);
            yyjson_mut_obj_add(exposed, yyjson_mut_strcpy(doc, port), yyjson_mut_obj(doc));
        }

        yyjson_mut_val *binding = yyjson_mut_arr_add_obj(doc, list);
        yyjson_mut_obj_add_strcpy(doc, binding, "HostPort", host_port);
        if (s->ports[i].local) {
            yyjson_mut_obj_add_str(doc, binding, "HostIp", "127.0.0.1");
        }
    }
}

/**
 * Describes a task's container the way Docker wants it.
 * @param t  the task
 * @return   the JSON, to be freed, or NULL if the task contains text that is
 *           not UTF-8
 */
static char *container_json(const at_worker_task *t) {
    const at_task  *s    = &t->spec;
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "Image", s->image);
    if (s->nargs) {
        yyjson_mut_obj_add_val(doc, root, "Cmd", yyjson_mut_arr_with_str(doc, s->args, s->nargs));
    }
    if (s->nenv) {
        yyjson_mut_obj_add_val(doc, root, "Env", yyjson_mut_arr_with_str(doc, s->env, s->nenv));
    }

    yyjson_mut_val *labels = yyjson_mut_obj_add_obj(doc, root, "Labels");
    yyjson_mut_obj_add_str(doc, labels, "atlas.cluster", at_worker_cluster());
    yyjson_mut_obj_add_str(doc, labels, "atlas.node", at_worker_settings_get()->node);
    yyjson_mut_obj_add_str(doc, labels, "atlas.owner", t->owner);
    yyjson_mut_obj_add_str(doc, labels, "atlas.task", t->id);
    yyjson_mut_obj_add_str(doc, labels, "atlas.record", t->record);

    yyjson_mut_val *host = yyjson_mut_obj_add_obj(doc, root, "HostConfig");
    yyjson_mut_obj_add_uint(doc, host, "NanoCpus", (uint64_t)s->resources.cpu_milli * 1000000u);
    yyjson_mut_obj_add_uint(doc, host, "Memory", s->resources.memory);
    add_ports(doc, root, host, s);
    add_mounts(doc, root, host, s);
    add_dns(doc, host);
    add_check(doc, root, labels, s);

    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

/**
 * Creates a task's container, the first step in starting it.
 * @param t  the task
 */
void at_launch_create(at_worker_task *t) {
    char error[512];
    t->busy = 1;
    if (!check_volumes(&t->spec, error, sizeof error)) {
        at_launch_fail(t, error);
        return;
    }

    char *json = container_json(t);
    if (!json) {
        at_launch_fail(t, "the task contains text that is not UTF-8");
        return;
    }

    char path[AT_TASK_NAME_MAX + 64];
    snprintf(path, sizeof path, "/containers/create?name=%s", t->name);
    at_docker_request(at_worker_docker(), "POST", path, json, AT_DOCKER_MS, 0, on_created, t);
    free(json);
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
