#include "web/state.h"

#include "atlas/state.h"
#include "core/json.h"
#include "services/status.h"

#include <stdio.h>
#include <string.h>
#include <yyjson.h>

/**
 * Identifies a description of services, so that a change is only made to what
 * the person was looking at: its FNV-1a hash.
 * @param text  the description, or NULL
 * @param len   its length
 * @param out   set to the hash
 */
void at_web_base(const char *text, size_t len, char out[17]) {
    uint64_t hash = 14695981039346656037u;
    for (size_t i = 0; text && i < len; i++) {
        hash = (hash ^ (unsigned char)text[i]) * 1099511628211u;
    }
    snprintf(out, 17, "%016llx", (unsigned long long)hash);
}

/**
 * Names the health of a copy.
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
    yyjson_mut_obj_add_str(doc, o, "node", t->info.node);
    yyjson_mut_obj_add_str(doc, o, "image", t->info.image);

    /* What it has claimed: CPUs, and memory in bytes. */
    yyjson_mut_obj_add_real(doc, o, "cpu", t->info.resources.cpu_milli / 1000.0);
    yyjson_mut_obj_add_uint(doc, o, "memory", t->info.resources.memory);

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
 * Adds a service, with its copies.
 * @param s     the state
 * @param doc   the JSON
 * @param list  where to add it
 * @param v     the service
 */
static void add_service(const at_web_state *s, yyjson_mut_doc *doc, yyjson_mut_val *list, const at_service *v) {
    static const char *const kinds[] = { [AT_STATUS_WELL] = "well", [AT_STATUS_BUSY] = "busy", [AT_STATUS_STUCK] = "stuck" };
    at_status                status;
    at_status_of(s->view, s->id, v, 1, &status);

    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, list);
    yyjson_mut_obj_add_str(doc, o, "name", v->task.group);
    yyjson_mut_obj_add_str(doc, o, "image", v->task.image);
    yyjson_mut_obj_add_uint(doc, o, "count", v->count);
    yyjson_mut_obj_add_uint(doc, o, "running", status.running);
    yyjson_mut_obj_add_str(doc, o, "kind", kinds[status.kind]);
    yyjson_mut_obj_add_strcpy(doc, o, "text", status.text);

    yyjson_mut_val *copies = yyjson_mut_obj_add_arr(doc, o, "copies");
    for (size_t i = 0; i < s->view->ntasks; i++) {
        const at_view_task *t = s->view->tasks[i];
        if (strcmp(t->info.status.task.owner, s->id) == 0 && strcmp(t->info.group, v->task.group) == 0) {
            add_task(doc, copies, t);
        }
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
 * @param s     the state
 * @param doc   the JSON
 * @param list  where to add it
 * @param n     the node
 */
static void add_node(const at_web_state *s, yyjson_mut_doc *doc, yyjson_mut_val *list, const at_node_info *n) {
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, list);
    yyjson_mut_obj_add_str(doc, o, "name", n->id);
    yyjson_mut_obj_add_str(doc, o, "status", at_node_status_word(n->status));
    yyjson_mut_obj_add_uint(doc, o, "cpu_used", n->used.cpu_milli);
    yyjson_mut_obj_add_uint(doc, o, "cpu", n->total.cpu_milli);
    yyjson_mut_obj_add_uint(doc, o, "memory_used", n->used.memory);
    yyjson_mut_obj_add_uint(doc, o, "memory", n->total.memory);
    yyjson_mut_obj_add_uint(doc, o, "tasks", count_tasks(s->view, n->id));

    at_json_add_offers(doc, o, n);
}

/**
 * Adds the managers that the cluster knows, and whether they are connected to
 * the leader, away, or removed.
 * @param s     the state
 * @param doc   the JSON
 * @param root  where to add them
 */
static void add_managers(const at_web_state *s, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "managers");
    for (size_t i = 0; i < s->view->nmanagers; i++) {
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, list);
        yyjson_mut_obj_add_str(doc, o, "id", s->view->managers[i].id);
        yyjson_mut_obj_add_str(doc, o, "status", at_manager_status_word(s->view->managers[i].status));
    }
}

/**
 * Adds the description of the services, for forms.
 * @param s     the state
 * @param doc   the JSON
 * @param root  where to add it
 */
static void add_description(const at_web_state *s, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM;
    yyjson_doc      *text  = s->text ? yyjson_read_opts((char *)(uintptr_t)s->text, s->len, flags, NULL, NULL) : NULL;
    yyjson_val      *list  = yyjson_obj_get(yyjson_doc_get_root(text), "services");
    char             base[17];
    at_web_base(s->text, s->len, base);
    yyjson_mut_obj_add_strcpy(doc, root, "base", base);
    yyjson_mut_obj_add_val(doc, root, "description", list ? yyjson_val_mut_copy(doc, list) : yyjson_mut_obj(doc));
    yyjson_doc_free(text);
}

/**
 * Describes everything that the page shows.
 * @param s    the state
 * @param len  set to the length of the result
 * @return     the JSON, to be freed; or NULL
 */
char *at_web_state_json(const at_web_state *s, size_t *len) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "cluster", s->cluster);
    yyjson_mut_obj_add_str(doc, root, "id", s->id);
    yyjson_mut_obj_add_bool(doc, root, "connected", s->connected);
    yyjson_mut_obj_add_str(doc, root, "fixed", s->fixed ? s->fixed : "");
    add_description(s, doc, root);

    yyjson_mut_val *services = yyjson_mut_obj_add_arr(doc, root, "services");
    for (size_t i = 0; i < s->services->n; i++) {
        add_service(s, doc, services, &s->services->items[i]);
    }
    yyjson_mut_val *nodes = yyjson_mut_obj_add_arr(doc, root, "nodes");
    for (size_t i = 0; i < s->view->nnodes; i++) {
        add_node(s, doc, nodes, &s->view->nodes[i]->info);
    }
    add_managers(s, doc, root);

    /* Tasks that run and are not of a service: started by hand, by another
     * manager, or of a service that was removed. */
    yyjson_mut_val *others = yyjson_mut_obj_add_arr(doc, root, "others");
    for (size_t i = 0; i < s->view->ntasks; i++) {
        const at_view_task *t    = s->view->tasks[i];
        int                 ours = strcmp(t->info.status.task.owner, s->id) == 0 && at_services_find(s->services, t->info.group);
        if (!ours && !at_task_final(t->info.status.state)) {
            add_task(doc, others, t);
        }
    }

    char *json = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, len);
    yyjson_mut_doc_free(doc);
    return json;
}
