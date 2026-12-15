/* What workers tell a master that has lost its cluster, before a recovery:
 * which instance they belong to, and how many containers they have. See
 * docs/recovery.md. It is kept in memory only: after a crash the workers tell
 * it again.
 *
 * It decides only which instance a recovery follows. What is taken over, and
 * which nodes are up, follows from what is committed later. */
#ifndef ATLAS_CENSUS_H
#define ATLAS_CENSUS_H

#include "net/instance.h"
#include "net/tls.h"

typedef struct {
    char        node[AT_ID_MAX + 1];
    at_instance instance; /* as it said */
    uint32_t    containers;
    int         valid; /* it has no instance, or one whose chain our CA signed */
} at_heard_worker;

/* Zero-initialize. */
typedef struct {
    at_heard_worker *workers;
    size_t           n;
    /* The valid blocks that workers brought, each once, as an encoded
     * at_block_set of one block with its certificate. */
    at_buf *blocks;
    size_t  nblocks;
} at_heard;

void at_heard_note(at_heard *h, const char *node, const at_instance *in, uint32_t containers, int valid, int with_blocks);
void at_heard_clear(at_heard *h);
void at_heard_blocks(at_heard *h, at_tls *tls, const char *cluster, const at_buf *set);
void at_heard_block_sets(const at_heard *h, at_arena *arena, at_block_set *out);
int  at_heard_has(const at_heard *h, const char *node);

const at_instance *at_heard_follow(const at_heard *h, const at_instance *journal, char *why, size_t size);
int                at_heard_reported(const at_heard_worker *w, const at_instance *follow);

#endif
