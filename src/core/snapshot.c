#include "core/cluster.h"
#include "core/util.h"

/**
 * Saves one node.
 *
 * @param n     the node
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_node(const at_node *n, at_save_cb save, void *ctx) {
    at_resources none = { 0, 0 }; /* what is used follows from the tasks */
    at_node_info m    = { 0, n->id, n->status, n->os, n->arch, n->total, none, n->volumes, n->nvolumes };
    at_buf       b    = { 0 };
    if (at_encode_node_info(&b, &m) != AT_OK) {
        at_die("cannot save node %s", n->id);
    }
    save(AT_SAVED_NODE, n->id, 0, b.data, b.len, ctx);
    at_buf_free(&b);
}

/**
 * Saves one task.
 *
 * @param t     the task
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_task(const at_cluster_task *t, at_save_cb save, void *ctx) {
    at_saved_task m = { t->spec, t->node->id, t->state, t->exit_code, t->message, t->epoch, t->seq, t->ended, (uint8_t)t->stop, t->health };
    at_buf        b = { 0 };
    if (at_encode_saved_task(&b, &m) != AT_OK) {
        at_die("cannot save task %s/%s", t->spec.owner, t->spec.task.id);
    }
    save(AT_SAVED_TASK, "", 0, b.data, b.len, ctx);
    at_buf_free(&b);
}

/**
 * Saves that the owner of a task has yet to see its end.
 *
 * @param t     the task
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_unseen(const at_cluster_task *t, at_save_cb save, void *ctx) {
    at_task_ref m = { t->spec.owner, t->spec.task.id };
    at_buf      b = { 0 };
    if (at_encode_task_ref(&b, &m) != AT_OK) {
        at_die("cannot save task %s/%s", m.owner, m.id);
    }
    save(AT_SAVED_UNSEEN, "", 0, b.data, b.len, ctx);
    at_buf_free(&b);
}

/**
 * Saves everything in a cluster, as a number of parts.
 *
 * @param c     the cluster
 * @param save  called with each part, in order
 * @param ctx   passed to save
 */
void at_cluster_save(const at_cluster *c, at_save_cb save, void *ctx) {
    int         role;
    const char *id;
    uint64_t    epoch;
    if (c->level != AT_FIRST_LEVEL) { /* which old masters do not know of */
        save(AT_SAVED_LEVEL, "", (uint64_t)c->level, NULL, 0, ctx);
    }
    for (size_t i = 0; at_fence_get(c->fence, i, &role, &id, &epoch); i++) {
        uint8_t byte = (uint8_t)role;
        save(AT_SAVED_EPOCH, id, epoch, &byte, 1, ctx);
    }
    for (size_t i = 0; i < c->nnodes; i++) {
        save_node(c->nodes[i], save, ctx);
    }
    for (size_t i = 0; i < c->ntasks; i++) {
        save_task(c->tasks[i], save, ctx);
        if (c->tasks[i]->unseen) { /* which needs language 9, as has been seen to */
            save_unseen(c->tasks[i], save, ctx);
        }
    }
    for (size_t i = 0; i < c->ndocuments; i++) {
        const at_stored_document *d = &c->documents[i];
        save(d->secret ? AT_SAVED_SECRET : AT_SAVED_DOCUMENT, d->name, 0, d->data, d->len, ctx);
    }
    save(AT_SAVED_ENDED, "", c->ended, NULL, 0, ctx);
    save(AT_SAVED_REVISION, "", c->revision, NULL, 0, ctx);
}

/**
 * Loads one node.
 *
 * @param c     the cluster
 * @param data  the saved node
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int load_node(at_cluster *c, const uint8_t *data, size_t len) {
    at_arena     arena = { 0 };
    at_node_info m;
    int          ok = at_decode_node_info(&arena, data, len, &m) == AT_OK && !at_cluster_node(c, m.id);
    if (ok) {
        at_node *n = at_cluster_add_node(c, m.id, m.os, m.arch);
        n->status  = m.status;
        n->total   = m.total;
        at_cluster_set_volumes(n, m.volumes, m.nvolumes);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Loads one task, whose node has been loaded already.
 *
 * @param c     the cluster
 * @param data  the saved task
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int load_task(at_cluster *c, const uint8_t *data, size_t len) {
    at_arena      arena = { 0 };
    at_saved_task m;
    at_node      *n = NULL;
    if (at_decode_saved_task(&arena, data, len, &m) == AT_OK) {
        n = at_cluster_node(c, m.node);
    }
    if (!n || at_cluster_find_task(c, m.start.owner, m.start.task.id)) {
        at_arena_free(&arena);
        return 0;
    }

    at_cluster_task *t = at_cluster_add_task(c, n, &m.start);
    t->exit_code       = m.exit_code;
    t->epoch           = m.epoch;
    t->seq             = m.seq;
    t->ended           = m.ended;
    t->stop            = m.stop;
    t->health          = m.health;
    at_cluster_load_state(t, m.state, m.message);
    at_arena_free(&arena);
    return 1;
}

/**
 * Loads that the owner of a task has yet to see its end.
 *
 * @param c     the cluster
 * @param data  which task
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int load_unseen(const at_cluster *c, const uint8_t *data, size_t len) {
    at_arena         arena = { 0 };
    at_task_ref      m;
    at_cluster_task *t = NULL;
    if (at_decode_task_ref(&arena, data, len, &m) == AT_OK) {
        t = at_cluster_find_task(c, m.owner, m.id);
    }
    if (t) {
        t->unseen = 1;
    }
    at_arena_free(&arena);
    return t != NULL;
}

/**
 * Loads a part of a saved cluster.
 *
 * @param c     the cluster, empty before the first part
 * @param kind  the kind of part
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 * @return      nonzero if it is valid
 */
int at_cluster_load(at_cluster *c, int kind, const char *id, uint64_t num, const uint8_t *data, size_t len) {
    uint64_t granted;
    switch (kind) {
    case AT_SAVED_EPOCH:
        return len == 1 && num && at_fence_admit(c->fence, data[0], id, num, &granted) == AT_OK;
    case AT_SAVED_NODE:
        return load_node(c, data, len);
    case AT_SAVED_TASK:
        return load_task(c, data, len);
    case AT_SAVED_UNSEEN:
        return load_unseen(c, data, len);
    case AT_SAVED_LEVEL:
        at_cluster_set_level(c, num);
        return 1;
    case AT_SAVED_ENDED:
        c->ended = num;
        return 1;
    case AT_SAVED_DOCUMENT:
        at_cluster_set_document(c, id, data, len);
        return 1;
    case AT_SAVED_SECRET:
        at_cluster_set_secret(c, id, data, len);
        return 1;
    case AT_SAVED_REVISION:
        c->revision = num;
        return 1;
    default:
        return 0;
    }
}
