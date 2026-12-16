#include "web/cluster.h"

#include "atlas/state.h"
#include "core/json.h"

#include <stdio.h>
#include <string.h>

/**
 * Adds the ports that a task has on its node, as "host:container", with
 * "/udp" for UDP and " (local)" for one that only that machine can reach.
 * @param doc  the JSON
 * @param o    the task
 * @param t    the task
 */
static void add_ports(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_view_task *t) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, o, "ports");
    for (uint32_t i = 0; i < t->info.nports; i++) {
        const at_port *p = &t->info.ports[i];
        char           text[48];
        snprintf(text, sizeof text, "%u:%u%s%s", p->host, p->container, p->protocol == AT_UDP ? "/udp" : "", p->local ? " (local)" : "");
        yyjson_mut_arr_add_strcpy(doc, list, text);
    }
}

/**
 * Names the health of a task.
 * @param health  an at_health
 * @return        its name, or ""
 */
static const char *health_word(int health) {
    return health == AT_HEALTH_GOOD ? "healthy" : health == AT_HEALTH_BAD   ? "unhealthy"
                                              : health == AT_HEALTH_UNKNOWN ? "not checked yet"
                                                                            : "";
}

/**
 * Adds a task.
 * @param doc   the JSON
 * @param list  where to add it
 * @param t     the task
 */
static void add_task(yyjson_mut_doc *doc, yyjson_mut_val *list, const at_view_task *t) {
    const at_task_status *s     = &t->info.status;
    int                   ended = at_task_final(s->state);
    yyjson_mut_val       *o     = yyjson_mut_arr_add_obj(doc, list);
    yyjson_mut_obj_add_str(doc, o, "owner", s->task.owner);
    yyjson_mut_obj_add_str(doc, o, "id", s->task.id);
    yyjson_mut_obj_add_str(doc, o, "group", t->info.group); /* as its manager chose it */
    yyjson_mut_obj_add_str(doc, o, "node", t->info.node);
    yyjson_mut_obj_add_str(doc, o, "image", t->info.image);

    /* What it has claimed: CPUs, and memory in bytes. */
    yyjson_mut_obj_add_real(doc, o, "cpu", t->info.resources.cpu_milli / 1000.0);
    yyjson_mut_obj_add_uint(doc, o, "memory", t->info.resources.memory);
    add_ports(doc, o, t);

    /* How it is doing. */
    yyjson_mut_obj_add_str(doc, o, "state", t->stopping && !ended ? "stopping" : at_task_state_name(s->state));
    yyjson_mut_obj_add_str(doc, o, "health", health_word(s->health));
    yyjson_mut_obj_add_str(doc, o, "message", s->message);
    yyjson_mut_obj_add_bool(doc, o, "ended", ended);
    if (s->state == AT_TASK_EXITED) {
        yyjson_mut_obj_add_int(doc, o, "code", s->exit_code);
    }
}

/**
 * Counts the tasks on a node.
 * @param v     the view
 * @param node  the node's ID
 * @return      how many have not ended
 */
static size_t count_tasks(const at_view *v, const char *node) {
    size_t n = 0;
    for (size_t i = 0; i < v->ntasks; i++) {
        n += !at_task_final(v->tasks[i]->info.status.state) && strcmp(v->tasks[i]->info.node, node) == 0;
    }
    return n;
}

/**
 * Adds a node.
 * @param doc   the JSON
 * @param list  where to add it
 * @param v     the view
 * @param n     the node
 */
static void add_node(yyjson_mut_doc *doc, yyjson_mut_val *list, const at_view *v, const at_node_info *n) {
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, list);
    yyjson_mut_obj_add_str(doc, o, "name", n->id);
    yyjson_mut_obj_add_str(doc, o, "status", at_node_status_word(n->status));
    yyjson_mut_obj_add_uint(doc, o, "cpu_used", n->used.cpu_milli);
    yyjson_mut_obj_add_uint(doc, o, "cpu", n->total.cpu_milli);
    yyjson_mut_obj_add_uint(doc, o, "memory_used", n->used.memory);
    yyjson_mut_obj_add_uint(doc, o, "memory", n->total.memory);
    yyjson_mut_obj_add_uint(doc, o, "tasks", count_tasks(v, n->id));

    at_json_add_offers(doc, o, n);
}

/**
 * Adds the nodes.
 * @param doc   the JSON
 * @param root  where to add them
 * @param v     the view
 */
static void add_nodes(yyjson_mut_doc *doc, yyjson_mut_val *root, const at_view *v) {
    yyjson_mut_val *nodes = yyjson_mut_obj_add_arr(doc, root, "nodes");
    for (size_t i = 0; i < v->nnodes; i++) {
        add_node(doc, nodes, v, &v->nodes[i]->info);
    }
}

/**
 * Adds the managers that the cluster knows, and whether they are connected to
 * the leader, away, or removed.
 * @param doc   the JSON
 * @param root  where to add them
 * @param v     the view
 * @param more  adds what else there is of a manager; or NULL
 */
static void add_managers(yyjson_mut_doc *doc, yyjson_mut_val *root, const at_view *v, at_web_manager_fn *more) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "managers");
    for (size_t i = 0; i < v->nmanagers; i++) {
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, list);
        yyjson_mut_obj_add_str(doc, o, "id", v->managers[i].id);
        yyjson_mut_obj_add_str(doc, o, "status", at_manager_status_word(v->managers[i].status));
        if (more) {
            more(doc, o, v->managers[i].id);
        }
    }
}

/**
 * Describes the cluster for the admins' page: its nodes, its managers, and
 * every task of whichever manager that the masters still have, also those
 * that have ended.
 * @param cluster  its name
 * @param v        the view
 * @param more     adds what else there is of a manager; or NULL
 * @param len      set to the length of the result
 * @return         the JSON, to be freed; or NULL
 */
char *at_web_cluster_json(const char *cluster, const at_view *v, at_web_manager_fn *more, size_t *len) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "cluster", cluster);
    add_nodes(doc, root, v);
    add_managers(doc, root, v, more);

    yyjson_mut_val *tasks = yyjson_mut_obj_add_arr(doc, root, "tasks");
    for (size_t i = 0; i < v->ntasks; i++) {
        add_task(doc, tasks, v->tasks[i]);
    }

    char *json = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, len);
    yyjson_mut_doc_free(doc);
    return json;
}
