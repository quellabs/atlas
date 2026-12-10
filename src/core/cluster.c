#include "core/cluster.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Creates an empty cluster.
 *
 * @param events  what to call when something changes
 * @return        the cluster
 */
at_cluster *at_cluster_create(const at_cluster_events *events) {
    at_cluster *c = at_xcalloc(1, sizeof *c);
    c->fence      = at_fence_create();
    if (!c->fence) {
        at_die("out of memory");
    }
    c->events = *events;
    return c;
}

/**
 * Frees a task.
 *
 * @param t  the task
 */
static void task_free(at_cluster_task *t) {
    at_arena_free(&t->arena);
    free(t);
}

/**
 * Frees a cluster.
 *
 * @param c  the cluster
 */
void at_cluster_free(at_cluster *c) {
    if (!c) {
        return;
    }
    for (size_t i = 0; i < c->nnodes; i++) {
        free(c->nodes[i]);
    }
    for (size_t i = 0; i < c->ntasks; i++) {
        task_free(c->tasks[i]);
    }
    free(c->nodes);
    free(c->tasks);
    at_fence_free(c->fence);
    free(c);
}

/**
 * Finds a node.
 *
 * @param c   the cluster
 * @param id  its ID
 * @return    the node, or NULL
 */
at_node *at_cluster_node(const at_cluster *c, const char *id) {
    for (size_t i = 0; i < c->nnodes; i++) {
        if (strcmp(c->nodes[i]->id, id) == 0) {
            return c->nodes[i];
        }
    }
    return NULL;
}

/**
 * Finds a task.
 *
 * @param c      the cluster
 * @param owner  the scheduler that owns the task
 * @param id     its ID
 * @return       the task, or NULL
 */
at_cluster_task *at_cluster_find_task(const at_cluster *c, const char *owner, const char *id) {
    for (size_t i = 0; i < c->ntasks; i++) {
        at_cluster_task *t = c->tasks[i];
        if (strcmp(t->spec.task.id, id) == 0 && strcmp(t->spec.owner, owner) == 0) {
            return t;
        }
    }
    return NULL;
}

/**
 * Tells whoever is listening that a node has changed.
 *
 * @param c  the cluster
 * @param n  the node
 */
static void node_changed(at_cluster *c, const at_node *n) {
    if (c->events.node_changed) {
        c->events.node_changed(n, c->events.ctx);
    }
}

/**
 * Tells whoever is listening that a task has changed.
 *
 * @param c  the cluster
 * @param t  the task
 */
static void task_changed(at_cluster *c, const at_cluster_task *t) {
    if (c->events.task_changed) {
        c->events.task_changed(t, c->events.ctx);
    }
}

/* ---- tasks ---- */

/**
 * Returns a task's resources to its node.
 *
 * @param t  the task
 */
static void release(at_cluster_task *t) {
    t->node->used_cpu -= t->spec.task.resources.cpu_milli;
    t->node->used_memory -= t->spec.task.resources.memory;
}

/**
 * Moves a task to another state, and frees its resources if it has ended.
 * Does nothing if it cannot move there.
 *
 * @param c          the cluster
 * @param t          the task
 * @param state      the new state
 * @param exit_code  the container's exit code
 * @param message    the reason, or ""
 */
static void set_state(at_cluster *c, at_cluster_task *t, uint8_t state, int32_t exit_code, const char *message) {
    if (at_task_transition(t->state, state) != AT_TRANSITION_CHANGED) {
        return;
    }
    t->state     = state;
    t->exit_code = exit_code;
    snprintf(t->message, sizeof t->message, "%s", message);
    if (at_task_final(state)) {
        release(t);
    }
    task_changed(c, t);
    if (at_task_final(state)) {
        node_changed(c, t->node);
    }
}

/**
 * Applies what a node says about a task. Ignored unless the task is on that
 * node and may move to that state.
 *
 * @param c     the cluster
 * @param node  the node's ID
 * @param s     the status
 */
void at_cluster_task_status(at_cluster *c, const char *node, const at_task_status *s) {
    at_cluster_task *t = at_cluster_find_task(c, s->task.owner, s->task.id);
    if (t && strcmp(t->node->id, node) == 0) {
        set_state(c, t, s->state, s->exit_code, s->message);
    }
}

/**
 * Notes that a task is to be stopped. It changes the cluster, if only through
 * a pointer in it.
 *
 * @param c     the cluster
 * @param stop  which task, and how
 * @return      the task, or NULL if there is nothing to stop
 */
// cppcheck-suppress constParameterPointer
at_cluster_task *at_cluster_task_stop(at_cluster *c, const at_task_stop *stop) {
    at_cluster_task *t = at_cluster_find_task(c, stop->task.owner, stop->task.id);
    if (!t || at_task_final(t->state)) {
        return NULL;
    }
    t->stop     = 1;
    t->grace_ms = stop->grace_ms;
    return t;
}

/* ---- nodes ---- */

/**
 * Notes that a node has connected. Adds it if it is new, and catches up on
 * its tasks.
 *
 * @param c   the cluster
 * @param id  its ID
 * @param r   its report
 */
void at_cluster_node_up(at_cluster *c, const char *id, const at_node_report *r) {
    at_node *n = at_cluster_node(c, id);
    if (!n) {
        c->nodes = at_xrealloc(c->nodes, (c->nnodes + 1) * sizeof *c->nodes);
        n = c->nodes[c->nnodes++] = at_xcalloc(1, sizeof *n);
        snprintf(n->id, sizeof n->id, "%s", id);
    }
    snprintf(n->os, sizeof n->os, "%s", r->os);
    snprintf(n->arch, sizeof n->arch, "%s", r->arch);
    n->total  = r->total;
    n->status = AT_NODE_UP;
    node_changed(c, n);

    for (uint32_t i = 0; i < r->ntasks; i++) {
        at_cluster_task_status(c, id, &r->tasks[i]);
    }

    /* A running task the node does not mention is gone. One that was not
     * running yet may simply not have reached the node: it is sent again. */
    for (size_t i = 0; i < c->ntasks; i++) {
        at_cluster_task *t = c->tasks[i];
        if (t->node != n || t->state != AT_TASK_RUNNING) {
            continue;
        }
        int found = 0;
        for (uint32_t k = 0; k < r->ntasks && !found; k++) {
            found = strcmp(r->tasks[k].task.id, t->spec.task.id) == 0 && strcmp(r->tasks[k].task.owner, t->spec.owner) == 0;
        }
        if (!found) {
            set_state(c, t, AT_TASK_LOST, -1, "the container disappeared");
        }
    }
}

/**
 * Notes that a node has disconnected.
 *
 * @param c   the cluster
 * @param id  its ID
 */
void at_cluster_node_down(at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (!n || n->status != AT_NODE_UP) {
        return;
    }
    n->status = AT_NODE_DOWN;
    node_changed(c, n);
}

/**
 * Gives up on a node, if it is still disconnected. Its tasks are lost.
 *
 * @param c   the cluster
 * @param id  its ID
 */
void at_cluster_node_lost(at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (!n || n->status != AT_NODE_DOWN) {
        return;
    }
    n->status = AT_NODE_LOST;
    for (size_t i = 0; i < c->ntasks; i++) {
        if (c->tasks[i]->node == n) {
            set_state(c, c->tasks[i], AT_TASK_LOST, -1, "the node was lost");
        }
    }
    node_changed(c, n);
}

/* ---- claims ---- */

/**
 * Checks whether a node has room for a task, and its ports free.
 *
 * @param c  the cluster
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it fits
 */
static int fits(const at_cluster *c, const at_node *n, const at_task *t) {
    uint64_t cpu = n->total.cpu_milli, memory = n->total.memory;
    if (n->used_cpu > cpu || t->resources.cpu_milli > cpu - n->used_cpu) {
        return 0;
    }
    if (n->used_memory > memory || t->resources.memory > memory - n->used_memory) {
        return 0;
    }
    for (uint32_t i = 0; i < t->nports; i++) {
        const at_port *p = &t->ports[i];
        for (uint32_t k = 0; k < i; k++) {
            if (t->ports[k].host == p->host && t->ports[k].protocol == p->protocol) {
                return 0;
            }
        }
        for (size_t k = 0; k < c->ntasks; k++) {
            const at_cluster_task *o = c->tasks[k];
            if (o->node != n || at_task_final(o->state)) {
                continue;
            }
            for (uint32_t q = 0; q < o->spec.task.nports; q++) {
                if (o->spec.task.ports[q].host == p->host && o->spec.task.ports[q].protocol == p->protocol) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

/**
 * Adds one task of a claim to the cluster.
 *
 * @param c      the cluster
 * @param owner  the scheduler that owns the task
 * @param epoch  the owner's epoch, or 0 if it is not fenced
 * @param seq    the claim's number
 * @param p      the task, and where it goes
 * @return       an at_claim_code
 */
static int place(at_cluster *c, const char *owner, uint64_t epoch, uint64_t seq, const at_placement *p) {
    at_node *n = at_cluster_node(c, p->node);
    if (!n || n->status != AT_NODE_UP) {
        return AT_CLAIM_UNKNOWN_NODE;
    }
    if (at_cluster_find_task(c, owner, p->task.id)) {
        return AT_CLAIM_DUPLICATE;
    }
    if (!fits(c, n, &p->task)) {
        return AT_CLAIM_NO_FIT;
    }

    /* Encoding and decoding it makes a copy that lives in the task's arena. */
    at_cluster_task *t     = at_xcalloc(1, sizeof *t);
    at_task_start    start = { owner, p->task };
    at_buf           b     = { 0 };
    if (at_encode_task_start(&b, &start) != AT_OK || at_decode_task_start(&t->arena, b.data, b.len, &t->spec) != AT_OK) {
        at_die("cannot copy a claimed task");
    }
    at_buf_free(&b);
    t->node  = n;
    t->state = AT_TASK_CLAIMED;
    t->epoch = epoch;
    t->seq   = seq;
    n->used_cpu += p->task.resources.cpu_milli;
    n->used_memory += p->task.resources.memory;

    if (c->ntasks == c->tasks_cap) {
        c->tasks_cap = c->tasks_cap ? c->tasks_cap * 2 : 64;
        c->tasks     = at_xrealloc(c->tasks, c->tasks_cap * sizeof *c->tasks);
    }
    c->tasks[c->ntasks++] = t;
    return AT_CLAIM_ACCEPTED;
}

/**
 * Checks a condition of a claim.
 *
 * @param c      the cluster
 * @param owner  the scheduler that owns the task
 * @param k      the condition
 * @return       nonzero if it holds
 */
static int holds(const at_cluster *c, const char *owner, const at_condition *k) {
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        if (!at_task_final(t->state) && strcmp(t->spec.owner, owner) == 0 && strcmp(t->node->id, k->node) == 0 && strcmp(t->spec.task.group, k->group) == 0) {
            return 0;
        }
    }
    return 1;
}

/**
 * Checks whether a claim is a repeat of one that was accepted.
 *
 * @param c      the cluster
 * @param owner  the scheduler that owns the task
 * @param epoch  the owner's epoch, or 0 if it is not fenced
 * @param claim  the claim
 * @return       nonzero if it is
 */
static int already_accepted(const at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim) {
    for (uint32_t i = 0; i < claim->nplacements; i++) {
        const at_cluster_task *t = at_cluster_find_task(c, owner, claim->placements[i].task.id);
        if (!t || t->epoch != epoch || t->seq != claim->seq) {
            return 0;
        }
    }
    return 1;
}

/**
 * Decides on a claim, all or nothing. Repeating an accepted claim is accepted
 * again, without effect.
 *
 * @param c       the cluster
 * @param owner   the scheduler that owns the task
 * @param epoch   the owner's epoch, or 0 if it is not fenced
 * @param claim   the claim
 * @param result  set to the answer
 */
void at_cluster_claim(at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim,
                      at_claim_result *result) {
    static const char *const messages[AT_CLAIM_CODES] = {
        "",
        "not enough resources, or a port is taken",
        "no such node, or it is not connected",
        "the task ID is in use",
        "a condition did not hold",
        "over quota",
        "a newer instance has taken over",
    };
    memset(result, 0, sizeof *result);
    result->seq      = claim->seq;
    result->revision = c->revision;

    int    code  = AT_CLAIM_ACCEPTED;
    size_t first = c->ntasks;
    if (epoch && !at_fence_current(c->fence, AT_ROLE_SCHEDULER, owner, epoch)) {
        code = AT_CLAIM_FENCED;
    } else if (!already_accepted(c, owner, epoch, claim)) {
        for (uint32_t i = 0; i < claim->nconditions && code == AT_CLAIM_ACCEPTED; i++) {
            result->index = i;
            if (!holds(c, owner, &claim->conditions[i])) {
                code = AT_CLAIM_CONDITION;
            }
        }
        for (uint32_t i = 0; i < claim->nplacements && code == AT_CLAIM_ACCEPTED; i++) {
            result->index = i;
            code          = place(c, owner, epoch, claim->seq, &claim->placements[i]);
        }
    }

    if (code != AT_CLAIM_ACCEPTED) {
        while (c->ntasks > first) { /* undo the part that did fit */
            at_cluster_task *t = c->tasks[--c->ntasks];
            release(t);
            task_free(t);
        }
    } else {
        result->index = 0;
        for (size_t i = first; i < c->ntasks; i++) {
            task_changed(c, c->tasks[i]);
            node_changed(c, c->tasks[i]->node);
        }
    }
    result->code    = (uint8_t)code;
    result->message = messages[code];
}
