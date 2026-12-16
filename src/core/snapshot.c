#include "core/cluster.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

/**
 * Saves one node.
 * @param n     the node
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_node(const at_node *n, at_save_cb save, void *ctx) {
    at_resources none = { 0, 0 }; /* what is used follows from the tasks */
    at_node_info m    = { 0, n->id, n->status, n->os, n->arch, n->total, none, n->volumes, n->nvolumes, NULL, 0, n->address };
    at_buf       b    = { 0 };
    if (at_encode_node_info(&b, &m) != AT_OK) {
        at_die("cannot save node %s", n->id);
    }
    save(AT_SAVED_NODE, n->id, 0, b.data, b.len, ctx);
    at_buf_free(&b);
}

/**
 * Saves one task.
 * @param t     the task
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_task(const at_cluster_task *t, at_save_cb save, void *ctx) {
    at_saved_task m = { t->spec, t->node->id, t->state, t->exit_code, t->message, t->epoch, t->seq, t->ended, (uint8_t)t->stop, t->health, (uint8_t)t->unseen, t->by, t->by_made, (uint8_t)t->taken_over };
    at_buf        b = { 0 };
    if (at_encode_saved_task(&b, &m) != AT_OK) {
        at_die("cannot save task %s/%s", t->spec.owner, t->spec.task.id);
    }
    save(AT_SAVED_TASK, "", 0, b.data, b.len, ctx);
    at_buf_free(&b);
}

/**
 * Saves one block of certificates.
 * @param s     the block
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_block(const at_stored_block *s, at_save_cb save, void *ctx) {
    at_arena       arena = { 0 };
    at_saved_block m     = { at_cluster_show_block(s), { 0 }, (uint32_t)s->cert };
    at_buf         b     = { 0 };
    if (at_decode_block(&arena, s->record.data, s->record.len, &m.block) != AT_OK || at_encode_saved_block(&b, &m) != AT_OK) {
        at_die("cannot save that %s is blocked", s->id);
    }
    save(AT_SAVED_BLOCK, "", 0, b.data, b.len, ctx);
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Saves the nodes, and then which of them have joined since a recovery and
 * which an admin trusts.
 * @param c     the cluster
 * @param save  called with what to save
 * @param ctx   passed to save
 */
static void save_nodes(const at_cluster *c, at_save_cb save, void *ctx) {
    for (size_t i = 0; i < c->nnodes; i++) {
        save_node(c->nodes[i], save, ctx);
    }

    for (size_t i = 0; i < c->nnodes; i++) {
        const at_node *n = c->nodes[i];
        if (n->joined) {
            save(AT_SAVED_JOINED, n->id, 0, NULL, 0, ctx);
        }
        if (n->trusted_by[0]) {
            save(AT_SAVED_TRUSTED, n->id, 0, (const uint8_t *)n->trusted_by, strlen(n->trusted_by), ctx);
        }
    }
}

/**
 * Saves everything in a cluster, as a number of parts.
 * @param c     the cluster
 * @param save  called with each part, in order
 * @param ctx   passed to save
 */
void at_cluster_save(const at_cluster *c, at_save_cb save, void *ctx) {
    int         role;
    const char *id;
    uint64_t    epoch;
    if (c->version) {
        save(AT_SAVED_VERSION, "", (uint64_t)c->version, NULL, 0, ctx);
    }
    for (size_t i = 0; at_fence_get(c->fence, i, &role, &id, &epoch); i++) {
        uint8_t bytes[2] = { (uint8_t)role, (uint8_t)at_fence_removed(c->fence, role, id) };
        save(AT_SAVED_EPOCH, id, epoch, bytes, 2, ctx);
    }

    /* The nodes come before what refers to them: a part is loaded as it comes. */
    save_nodes(c, save, ctx);

    /* What recoveries have left. */
    if (c->chain.n) {
        save(AT_SAVED_CHAIN, "", 0, c->chain_data.data, c->chain_data.len, ctx);
    }
    if (c->recovering) {
        save(AT_SAVED_RECOVERING, "", 1, NULL, 0, ctx);
    }
    if (c->history.len) {
        save(AT_SAVED_HISTORY, "", 0, c->history.data, c->history.len, ctx);
    }

    for (size_t i = 0; i < c->ntasks; i++) {
        save_task(c->tasks[i], save, ctx);
    }
    for (size_t i = 0; i < c->ndocuments; i++) {
        const at_stored_document *d = &c->documents[i];
        save(d->secret ? AT_SAVED_SECRET : AT_SAVED_DOCUMENT, d->name, 0, d->data, d->len, ctx);
    }

    /* The certificates come before the blocks that refer to them. */
    for (size_t i = 0; i < c->ncerts; i++) {
        save(AT_SAVED_CERT, "", i, c->certs[i].data, c->certs[i].len, ctx);
    }
    for (size_t i = 0; i < c->nblocks; i++) {
        save_block(&c->blocks[i], save, ctx);
    }

    save(AT_SAVED_ENDED, "", c->ended, NULL, 0, ctx);
    save(AT_SAVED_REVISION, "", c->revision, NULL, 0, ctx);
}

/**
 * Loads an identity's epoch, and whether an admin removed it.
 * @param c     the cluster
 * @param id    its ID
 * @param num   its epoch
 * @param data  its role, then 1 if it was removed
 * @param len   length of the data
 * @return      nonzero if it is valid
 */
static int load_epoch(at_cluster *c, const char *id, uint64_t num, const uint8_t *data, size_t len) {
    uint64_t granted;
    if (len != 2 || !num || data[1] > 1 || at_fence_admit(c->fence, data[0], id, num, &granted) != AT_OK) {
        return 0;
    }
    at_fence_set_removed(c->fence, data[0], id, data[1]);
    return 1;
}

/**
 * Loads one node.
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
        snprintf(n->address, sizeof n->address, "%s", m.address);
        at_cluster_set_volumes(n, m.volumes, m.nvolumes);
    }

    at_arena_free(&arena);
    return ok;
}

/**
 * Loads one task, whose node has been loaded already.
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
    t->unseen          = m.unseen;

    /* Whether it was taken over in a recovery, and with whose proof. */
    t->by_made    = m.by_made;
    t->taken_over = m.taken_over;
    snprintf(t->by, sizeof t->by, "%s", m.by);

    /* A task that has ended gives its resources back. */
    at_cluster_load_state(t, m.state, m.message);
    at_arena_free(&arena);
    return 1;
}

/**
 * Loads one block of certificates.
 * @param c     the cluster
 * @param data  the saved block
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int load_block(at_cluster *c, const uint8_t *data, size_t len) {
    at_arena       arena = { 0 };
    at_saved_block m;
    int            ok = at_decode_saved_block(&arena, data, len, &m) == AT_OK && m.cert < c->ncerts;
    if (ok) {
        at_cert cert = { c->certs[m.cert].data, (uint32_t)c->certs[m.cert].len };
        at_cluster_block(c, &m.info, &m.block, &cert);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Loads the certificate of an admin who signed a block.
 * @param c      the cluster
 * @param place  where it was
 * @param data   the certificate
 * @param len    its length
 * @return       nonzero if it is valid
 */
static int load_cert(at_cluster *c, uint64_t place, const uint8_t *data, size_t len) {
    if (place != c->ncerts || !len || len > AT_MAX_CERT) {
        return 0;
    }
    c->certs            = at_xrealloc(c->certs, (c->ncerts + 1) * sizeof *c->certs);
    c->certs[c->ncerts] = (at_buf){ 0 };
    at_buf_add(&c->certs[c->ncerts++], data, len);
    return 1;
}

/**
 * Loads that a node has joined since the cluster was recovered.
 * @param c   the cluster
 * @param id  the node
 * @return    nonzero if it is valid
 */
static int load_joined(const at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (n) {
        n->joined = 1;
    }
    return n != NULL;
}

/**
 * Loads that an admin trusts an unverified node.
 * @param c    the cluster
 * @param id   the node
 * @param by   the admin, not ending in a zero
 * @param len  its length
 * @return     nonzero if it is valid
 */
static int load_trusted(const at_cluster *c, const char *id, const uint8_t *by, size_t len) {
    at_node *n = at_cluster_node(c, id);
    if (!n || !len || len > AT_ID_MAX) {
        return 0;
    }
    memcpy(n->trusted_by, by, len);
    n->trusted_by[len] = 0;
    return 1;
}

/**
 * Loads the blocks that the last recovery started from.
 * @param c     the cluster
 * @param data  an encoded at_block_set
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int load_history(at_cluster *c, const uint8_t *data, size_t len) {
    at_arena     arena = { 0 };
    at_block_set m;
    int          ok = at_decode_block_set(&arena, data, len, &m) == AT_OK;
    if (ok) {
        c->history.len = 0;
        at_buf_add(&c->history, data, len);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Loads a part of a saved cluster.
 * @param c     the cluster, empty before the first part
 * @param kind  the kind of part
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 * @return      nonzero if it is valid
 */
int at_cluster_load(at_cluster *c, int kind, const char *id, uint64_t num, const uint8_t *data, size_t len) {
    switch (kind) {
    /* Epochs, nodes and tasks. */
    case AT_SAVED_EPOCH:
        return load_epoch(c, id, num, data, len);
    case AT_SAVED_NODE:
        return load_node(c, data, len);
    case AT_SAVED_TASK:
        return load_task(c, data, len);

    /* Texts. */
    case AT_SAVED_DOCUMENT:
        at_cluster_set_document(c, id, data, len);
        return 1;
    case AT_SAVED_SECRET:
        at_cluster_set_secret(c, id, data, len);
        return 1;

    /* Blocked certificates. */
    case AT_SAVED_BLOCK:
        return load_block(c, data, len);
    case AT_SAVED_CERT:
        return load_cert(c, num, data, len);

    /* How many tasks have ended so far: it orders their ends. */
    case AT_SAVED_ENDED:
        c->ended = num;
        return 1;

    /* The version of the state, and how many changes it has had. */
    case AT_SAVED_VERSION:
        at_cluster_set_version(c, num);
        return 1;
    case AT_SAVED_REVISION:
        c->revision = num;
        return 1;

    /* A recovery, and what it has left. */
    case AT_SAVED_CHAIN:
        return at_cluster_set_chain(c, data, len);
    case AT_SAVED_RECOVERING:
        c->recovering = 1;
        return 1;

    case AT_SAVED_JOINED:
        return load_joined(c, id);
    case AT_SAVED_TRUSTED:
        return load_trusted(c, id, data, len);
    case AT_SAVED_HISTORY:
        return load_history(c, data, len);

    default:
        return 0;
    }
}
