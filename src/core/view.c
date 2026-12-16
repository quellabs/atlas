#include "core/view.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Finds a node.
 * @param v   the view
 * @param id  its ID
 * @return    the node, or NULL
 */
at_view_node *at_view_find_node(const at_view *v, const char *id) {
    for (size_t i = 0; i < v->nnodes; i++) {
        if (strcmp(v->nodes[i]->info.id, id) == 0) {
            return v->nodes[i];
        }
    }
    return NULL;
}

/**
 * Finds a task.
 * @param v      the view
 * @param owner  the manager that owns it
 * @param id     its ID
 * @return       the task, or NULL
 */
at_view_task *at_view_find_task(const at_view *v, const char *owner, const char *id) {
    for (size_t i = 0; i < v->ntasks; i++) {
        const at_task_ref *ref = &v->tasks[i]->info.status.task;
        if (strcmp(ref->owner, owner) == 0 && strcmp(ref->id, id) == 0) {
            return v->tasks[i];
        }
    }
    return NULL;
}

/**
 * Remembers what the master says about a node.
 * @param v  the view
 * @param f  the master's message
 * @return   the node, or NULL if the message is not valid
 */
at_view_node *at_view_got_node(at_view *v, const at_frame *f) {
    at_arena     arena = { 0 };
    at_node_info info;
    if (at_decode_node_info(&arena, f->data, f->len, &info) != AT_OK) {
        at_arena_free(&arena);
        return NULL;
    }

    at_view_node *n = at_view_find_node(v, info.id);
    if (!n) {
        n                     = at_xcalloc(1, sizeof *n);
        v->nodes              = at_xrealloc(v->nodes, (v->nnodes + 1) * sizeof *v->nodes);
        v->nodes[v->nnodes++] = n;
    }

    at_arena_free(&n->arena);
    n->arena = arena;
    n->info  = info;
    return n;
}

/**
 * Remembers whether a manager is connected, away or removed.
 * @param v  the view
 * @param f  the master's message
 * @return   0 if the message is not valid
 */
int at_view_got_manager(at_view *v, const at_frame *f) {
    at_arena          arena = { 0 };
    at_manager_status m;
    if (at_decode_manager_status(&arena, f->data, f->len, &m) != AT_OK) {
        at_arena_free(&arena);
        return 0;
    }

    /* A manager that we hear of for the first time. */
    size_t i = 0;
    while (i < v->nmanagers && strcmp(v->managers[i].id, m.id) != 0) {
        i++;
    }
    if (i == v->nmanagers) {
        v->managers = at_xrealloc(v->managers, (v->nmanagers + 1) * sizeof *v->managers);
        snprintf(v->managers[v->nmanagers++].id, sizeof v->managers->id, "%s", m.id);
    }

    v->managers[i].status = m.status;
    at_arena_free(&arena);
    return 1;
}

/**
 * Names a port.
 * @param p    the port
 * @param out  set to the name, such as 80 or 53/udp
 */
void at_view_port_name(const at_taken_port *p, char out[AT_PORT_NAME]) {
    snprintf(out, AT_PORT_NAME, "%u%s", (unsigned)p->port, p->protocol == AT_UDP ? "/udp" : "");
}

/**
 * Remembers what the master says about a task.
 * @param v  the view
 * @param f  the master's message
 * @return   the task, or NULL if the message is not valid
 */
at_view_task *at_view_got_task(at_view *v, const at_frame *f) {
    at_arena     arena = { 0 };
    at_task_info info;
    if (at_decode_task_info(&arena, f->data, f->len, &info) != AT_OK) {
        at_arena_free(&arena);
        return NULL;
    }

    at_view_task *t = at_view_find_task(v, info.status.task.owner, info.status.task.id);
    if (!t) {
        t                     = at_xcalloc(1, sizeof *t);
        v->tasks              = at_xrealloc(v->tasks, (v->ntasks + 1) * sizeof *v->tasks);
        v->tasks[v->ntasks++] = t;
    }

    at_arena_free(&t->arena);
    t->arena = arena;
    t->info  = info;
    if (info.stopping) {
        t->stopping = 1;
    }
    return t;
}

/**
 * Checks whether a node is connected and has a volume.
 * @param n     the node
 * @param name  the volume's name
 * @return      nonzero if it has
 */
int at_view_has_volume(const at_view_node *n, const char *name) {
    for (uint32_t i = 0; n->info.status == AT_NODE_UP && i < n->info.nvolumes; i++) {
        if (strcmp(n->info.volumes[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks whether a node is connected and has the volumes that a task needs.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it has
 */
int at_view_has_volumes(const at_view_node *n, const at_task *t) {
    for (uint32_t i = 0; i < t->nmounts; i++) {
        if (!at_view_has_volume(n, t->mounts[i].volume)) {
            return 0;
        }
    }
    return n->info.status == AT_NODE_UP;
}

/**
 * Finds a volume that a task needs and no connected node has.
 * @param v  the view
 * @param t  the task
 * @return   the volume's name, or NULL if there is none
 */
const char *at_view_missing_volume(const at_view *v, const at_task *t) {
    for (uint32_t i = 0; i < t->nmounts; i++) {
        size_t k = 0;
        while (k < v->nnodes && !at_view_has_volume(v->nodes[k], t->mounts[i].volume)) {
            k++;
        }
        if (k == v->nnodes) {
            return t->mounts[i].volume;
        }
    }
    return NULL;
}

/**
 * Checks whether a node has room for a task: it is connected, has enough free
 * resources and has the volumes. Its ports may still be taken.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it has
 */
int at_view_has_room(const at_view_node *n, const at_task *t) {
    const at_resources *total = &n->info.total, *used = &n->info.used, *r = &t->resources;
    if (!at_view_has_volumes(n, t) || used->cpu_milli > total->cpu_milli || used->memory > total->memory) {
        return 0;
    }
    return r->cpu_milli <= total->cpu_milli - used->cpu_milli && r->memory <= total->memory - used->memory;
}

/**
 * Checks whether a node can run a task: it has room for it, and its ports are
 * free.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it can
 */
int at_view_fits(const at_view_node *n, const at_task *t) {
    for (uint32_t i = 0; i < t->nports; i++) {
        for (uint32_t k = 0; k < n->info.nports; k++) {
            const at_taken_port *p = &n->info.ports[k];
            if (p->port == t->ports[i].host && p->protocol == t->ports[i].protocol) {
                return 0;
            }
        }
    }
    return at_view_has_room(n, t);
}

/**
 * Forgets a task.
 * @param v  the view
 * @param t  the task
 */
void at_view_remove_task(at_view *v, at_view_task *t) {
    size_t i = 0;
    while (v->tasks[i] != t) {
        i++;
    }
    memmove(v->tasks + i, v->tasks + i + 1, (--v->ntasks - i) * sizeof *v->tasks); /* they stay in order */
    at_arena_free(&t->arena);
    free(t);
}

/**
 * Forgets everything.
 * @param v  the view
 */
void at_view_clear(at_view *v) {
    for (size_t i = 0; i < v->nnodes; i++) {
        at_arena_free(&v->nodes[i]->arena);
        free(v->nodes[i]);
    }
    for (size_t i = 0; i < v->ntasks; i++) {
        at_arena_free(&v->tasks[i]->arena);
        free(v->tasks[i]);
    }

    free(v->nodes);
    free(v->tasks);
    free(v->managers);
    memset(v, 0, sizeof *v);
}
