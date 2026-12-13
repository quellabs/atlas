/* Blocked certificates. An admin signs a block; once it is committed, nobody
 * with a certificate made for that ID until then is let in, and whoever is
 * connected with one is shut out. Workers keep the blocks, so that a recovery
 * still knows them when all masters are lost. See docs/security.md. */
#ifndef ATLAS_BLOCKS_H
#define ATLAS_BLOCKS_H

#include "master/peers/peers.h"
#include "master/state/record.h"
#include "net/block.h"

void at_blocks_send(const at_link *only);
int  at_blocks_pending(void);
void at_blocks_reset(void);
int  at_blocks_fit(const at_block_set *m);
void at_blocks_take_late(const char *node, const at_block_set *set, const at_block *b);
int  at_blocks_add(const at_link *l, const at_frame *f, at_arena *arena);
void at_blocks_list(const at_link *l, const at_frame *f);
void at_blocks_apply(const at_record *r);
void at_blocks_start_history(const at_block_set *history);

#endif
