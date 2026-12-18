#include "atlas/state.h"
#include "worker/docker/runtime.h"

#include <stdio.h>
#include <yyjson.h>

/**
 * Describes the volumes a container is to have, and when Docker may kill it.
 * As mounts rather than "Binds": with those Docker would create a directory
 * that does not exist.
 * @param doc   the JSON document
 * @param root  the description of the container
 * @param host  its "HostConfig"
 * @param s     what the container is to be
 */
static void add_mounts(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_runtime_spec *s) {
    const at_task  *t      = s->spec;
    yyjson_mut_val *mounts = yyjson_mut_obj_add_arr(doc, host, "Mounts");
    for (uint32_t i = 0; i < t->nmounts; i++) {
        yyjson_mut_val *m = yyjson_mut_arr_add_obj(doc, mounts);
        yyjson_mut_obj_add_str(doc, m, "Type", "bind");
        yyjson_mut_obj_add_str(doc, m, "Source", s->sources[i]);
        yyjson_mut_obj_add_str(doc, m, "Target", t->mounts[i].path);
        yyjson_mut_obj_add_bool(doc, m, "ReadOnly", t->mounts[i].read_only);
    }

    /* Docker remembers this, so it also counts after the worker restarts. */
    uint32_t ms = t->stop_ms ? t->stop_ms : AT_DEFAULT_STOP_MS;
    yyjson_mut_obj_add_uint(doc, root, "StopTimeout", (ms + 999) / 1000);
}

/**
 * Describes a task's health check, if it has one. Docker carries it out, and
 * tells the outcome in its list of containers.
 * @param doc     the JSON document
 * @param root    the description of the container
 * @param labels  its "Labels"
 * @param t       the task
 */
static void add_check(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *labels, const at_task *t) {
    if (!t->ncheck) {
        return;
    }
    yyjson_mut_val *check = yyjson_mut_obj_add_obj(doc, root, "Healthcheck");
    yyjson_mut_val *test  = yyjson_mut_obj_add_arr(doc, check, "Test");
    yyjson_mut_arr_add_str(doc, test, "CMD");
    for (uint32_t i = 0; i < t->ncheck; i++) {
        yyjson_mut_arr_add_str(doc, test, t->check[i]);
    }

    /* In nanoseconds. At first it checks every second, so that a copy that
     * starts fast counts as healthy fast; before version 25 Docker ignores
     * that. */
    uint64_t second = 1000000000u;
    yyjson_mut_obj_add_uint(doc, check, "Interval", t->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "Timeout", t->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartPeriod", t->grace_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartInterval", second);
    yyjson_mut_obj_add_uint(doc, check, "Retries", 3);

    /* An image can have a check of its own, which is not ours to act on. */
    yyjson_mut_obj_add_str(doc, labels, "atlas.check", "1");
}

/**
 * Describes where a container looks up names.
 * @param doc   the JSON document
 * @param host  its "HostConfig"
 * @param s     what the container is to be
 */
static void add_dns(yyjson_mut_doc *doc, yyjson_mut_val *host, const at_runtime_spec *s) {
    if (!s->ndns) {
        return;
    }
    yyjson_mut_obj_add_val(doc, host, "Dns", yyjson_mut_arr_with_str(doc, (const char **)s->dns, s->ndns));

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
 * @param t     the task
 */
static void add_ports(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_task *t) {
    yyjson_mut_val *exposed  = yyjson_mut_obj_add_obj(doc, root, "ExposedPorts");
    yyjson_mut_val *bindings = yyjson_mut_obj_add_obj(doc, host, "PortBindings");
    for (uint32_t i = 0; i < t->nports; i++) {
        char port[16], host_port[8];
        snprintf(port, sizeof port, "%u/%s", t->ports[i].container, t->ports[i].protocol == AT_UDP ? "udp" : "tcp");
        snprintf(host_port, sizeof host_port, "%u", t->ports[i].host);

        /* The first binding of a port also exposes it. */
        yyjson_mut_val *list = yyjson_mut_obj_get(bindings, port);
        if (!list) {
            list = yyjson_mut_arr(doc);
            yyjson_mut_obj_add(bindings, yyjson_mut_strcpy(doc, port), list);
            yyjson_mut_obj_add(exposed, yyjson_mut_strcpy(doc, port), yyjson_mut_obj(doc));
        }

        yyjson_mut_val *binding = yyjson_mut_arr_add_obj(doc, list);
        yyjson_mut_obj_add_strcpy(doc, binding, "HostPort", host_port);
        if (t->ports[i].local) {
            yyjson_mut_obj_add_str(doc, binding, "HostIp", "127.0.0.1");
        }
    }
}

/**
 * Describes a container the way Docker wants it.
 * @param s  what it is to be
 * @return   the JSON, to be freed, or NULL if the task contains text that is
 *           not UTF-8
 */
char *at_docker_container_json(const at_runtime_spec *s) {
    const at_task  *t    = s->spec;
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "Image", t->image);
    if (t->nargs) {
        yyjson_mut_obj_add_val(doc, root, "Cmd", yyjson_mut_arr_with_str(doc, t->args, t->nargs));
    }
    if (t->nenv) {
        yyjson_mut_obj_add_val(doc, root, "Env", yyjson_mut_arr_with_str(doc, t->env, t->nenv));
    }

    yyjson_mut_val *labels = yyjson_mut_obj_add_obj(doc, root, "Labels");
    yyjson_mut_obj_add_str(doc, labels, "atlas.cluster", s->cluster);
    yyjson_mut_obj_add_str(doc, labels, "atlas.node", s->node);
    yyjson_mut_obj_add_str(doc, labels, "atlas.owner", s->owner);
    yyjson_mut_obj_add_str(doc, labels, "atlas.task", s->task);
    yyjson_mut_obj_add_str(doc, labels, "atlas.record", s->record);

    yyjson_mut_val *host = yyjson_mut_obj_add_obj(doc, root, "HostConfig");
    yyjson_mut_obj_add_uint(doc, host, "NanoCpus", (uint64_t)t->resources.cpu_milli * 1000000u);
    yyjson_mut_obj_add_uint(doc, host, "Memory", t->resources.memory);
    add_ports(doc, root, host, t);
    add_mounts(doc, root, host, s);
    add_dns(doc, host, s);
    add_check(doc, root, labels, t);

    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}
