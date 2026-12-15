#include "master/recovery/census.h"

#include "core/util.h"
#include "net/block.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Notes what a worker said, in place of what it said before. A worker brings
 * the blocks it keeps only once it has heard that no master leads: what it
 * says before that is not noted, so that what was heard never looks complete
 * while blocks are missing.
 * @param h            what was heard
 * @param node         its node
 * @param in           its instance, which is copied
 * @param containers   how many it has
 * @param valid        whether its chain is valid
 * @param with_blocks  whether it brought its blocks, also if it keeps none
 */
void at_heard_note(at_heard *h, const char *node, const at_instance *in, uint32_t containers, int valid, int with_blocks) {
    if (!with_blocks) {
        return;
    }

    size_t i = 0;
    while (i < h->n && strcmp(h->workers[i].node, node) != 0) {
        i++;
    }
    if (i == h->n && h->n == AT_MAX_CENSUS) {
        return;
    }
    if (i == h->n) {
        h->workers = at_xrealloc(h->workers, (h->n + 1) * sizeof *h->workers);
        memset(&h->workers[h->n++], 0, sizeof *h->workers);
    }

    at_heard_worker *w = &h->workers[i];
    snprintf(w->node, sizeof w->node, "%s", node);
    at_instance_set(&w->instance, in->instance, in->generation, in->from, in->chain);
    w->containers = containers;
    w->valid      = valid;
}

/**
 * Forgets everything that was heard.
 * @param h  what was heard
 */
void at_heard_clear(at_heard *h) {
    for (size_t i = 0; i < h->n; i++) {
        at_instance_free(&h->workers[i].instance);
    }
    for (size_t i = 0; i < h->nblocks; i++) {
        at_buf_free(&h->blocks[i]);
    }
    free(h->workers);
    free(h->blocks);
    memset(h, 0, sizeof *h);
}

/**
 * Keeps one block that a worker brought, unless it was brought already.
 * @param h  what was heard
 * @param b  the block
 * @param c  the certificate of who signed it
 */
static void keep_block(at_heard *h, const at_block *b, const at_cert *c) {
    at_block_set one = { (at_block *)(uintptr_t)b, 1, (at_cert *)(uintptr_t)c, 1 };
    at_buf       e   = { 0 };
    if (at_encode_block_set(&e, &one) != AT_OK) {
        return;
    }

    /* Workers bring the same blocks; each is kept once. */
    for (size_t i = 0; i < h->nblocks; i++) {
        if (h->blocks[i].len == e.len && memcmp(h->blocks[i].data, e.data, e.len) == 0) {
            at_buf_free(&e);
            return;
        }
    }
    h->blocks               = at_xrealloc(h->blocks, (h->nblocks + 1) * sizeof *h->blocks);
    h->blocks[h->nblocks++] = e;
}

/**
 * Keeps the blocks that a worker brought, each once, if an admin of this
 * cluster signed them. When they count is decided when the history is put
 * together. There is room for twice as many as the masters keep: the rest is
 * left out, and the history then has to do without it.
 * @param h        what was heard
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param set      an encoded at_block_set
 */
void at_heard_blocks(at_heard *h, at_tls *tls, const char *cluster, const at_buf *set) {
    at_arena     arena = { 0 };
    at_block_set m;
    at_signer    who;
    if (!set->len || at_decode_block_set(&arena, set->data, set->len, &m) != AT_OK) {
        at_arena_free(&arena);
        return;
    }

    for (uint32_t i = 0; i < m.nblocks && h->nblocks < 2 * AT_MAX_BLOCKS; i++) {
        const at_cert *c = at_block_cert(&m, &m.blocks[i]);
        if (at_block_check(tls, cluster, &m.blocks[i], c, &who)) {
            keep_block(h, &m.blocks[i], c);
        }
    }
    at_arena_free(&arena);
}

/**
 * Gives the blocks that workers brought.
 * @param h      what was heard
 * @param arena  owns what is decoded
 * @param out    room for h->nblocks sets: set to one for each block
 */
void at_heard_block_sets(const at_heard *h, at_arena *arena, at_block_set *out) {
    for (size_t i = 0; i < h->nblocks; i++) {
        if (at_decode_block_set(arena, h->blocks[i].data, h->blocks[i].len, &out[i]) == AT_OK) {
            continue;
        }
        memset(&out[i], 0, sizeof out[i]);
    }
}

/**
 * Checks whether the worker of a node has reported.
 * @param h     what was heard
 * @param node  the node
 * @return      nonzero if it has
 */
int at_heard_has(const at_heard *h, const char *node) {
    for (size_t i = 0; i < h->n; i++) {
        if (strcmp(h->workers[i].node, node) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Finds the newest instance that was heard of: that of the longest chain.
 * @param h        what was heard
 * @param journal  the instance of our journal, or NULL
 * @return         it, or NULL if nobody has one
 */
static const at_instance *newest(const at_heard *h, const at_instance *journal) {
    const at_instance *best = journal;
    for (size_t i = 0; i < h->n; i++) {
        const at_instance *in = &h->workers[i].instance;
        if (in->instance && (!best || in->generation > best->generation)) {
            best = in;
        }
    }
    return best;
}

/**
 * Finds a worker whose instance is not on a chain: a fork, or a chain that
 * our CA did not sign.
 * @param h       what was heard
 * @param follow  the chain
 * @return        the worker, or NULL if there is none
 */
static const at_heard_worker *off_chain(const at_heard *h, const at_instance *follow) {
    for (size_t i = 0; i < h->n; i++) {
        const at_heard_worker *w = &h->workers[i];
        if (w->instance.instance && (!w->valid || !at_instance_on_chain(&w->instance, follow))) {
            return w;
        }
    }
    return NULL;
}

/**
 * Decides which instance a recovery follows: the newest one, if all instances
 * that were heard of lie on its chain, and the journal has that one. Otherwise
 * a person has to decide.
 * @param h        what was heard
 * @param journal  the instance of our journal, or NULL if we have none
 * @param why      set to the reason, if there is none to follow
 * @param size     room in why
 * @return         the instance, or NULL
 */
const at_instance *at_heard_follow(const at_heard *h, const at_instance *journal, char *why, size_t size) {
    const at_instance     *best = newest(h, journal);
    const at_heard_worker *off  = best ? off_chain(h, best) : NULL;
    if (!best) {
        snprintf(why, size, "no worker that belongs to an instance of the cluster has reported, and this master has no journal");
        return NULL;
    }

    /* Every instance that was heard of has to lie on its chain. */
    if (off && !off->valid) {
        snprintf(why, size, "node %s belongs to instance %016llx, whose recoveries this cluster's CA did not sign", off->node, (unsigned long long)off->instance.instance);
        return NULL;
    }
    if (off) {
        snprintf(why, size, "the cluster has split: node %s belongs to instance %016llx, which is not on the chain of %016llx; decide which one goes on", off->node,
                 (unsigned long long)off->instance.instance, (unsigned long long)best->instance);
        return NULL;
    }

    if (journal && journal->instance != best->instance) {
        snprintf(why, size, "this master's journal is of instance %016llx, and workers belong to the newer %016llx: recovering from it would undo what was done since",
                 (unsigned long long)journal->instance, (unsigned long long)best->instance);
        return NULL;
    }
    return best;
}

/**
 * Tells what a worker's instance has to do with the one that a recovery
 * follows.
 * @param w       the worker
 * @param follow  that instance, or NULL if there is none
 * @return        an at_reported
 */
int at_heard_reported(const at_heard_worker *w, const at_instance *follow) {
    if (!w->instance.instance) {
        return AT_REPORTED_NONE;
    }
    return follow && w->valid && at_instance_on_chain(&w->instance, follow) ? AT_REPORTED_ON_CHAIN : AT_REPORTED_OTHER;
}
