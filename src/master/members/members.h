/* The masters: who they are, which of them leads, and how masters join and
 * are removed. Workers and managers are told where the masters are, and we
 * keep that in our folder, with the cluster we belong to: a master that has
 * lost its journal must not start another cluster. See docs/setup.md. */
#ifndef ATLAS_MEMBERS_H
#define ATLAS_MEMBERS_H

#include "master/peers/peers.h"

int         at_members_add_address(const char *address);
void        at_members_load(void);
void        at_members_free(void);
void        at_members_tell(void);
void        at_members_keep_master(void);
void        at_members_message(at_peer *p, const at_frame *f);
void        at_members_list(const at_link *l, const at_frame *f);
int         at_members_remove(at_link *l, const at_frame *f, at_arena *arena);
const char *at_members_needed(const char *id, int removing);
void        at_members_lead(int leading, void *ctx);
int         at_members_refuse_removed(at_link *l);
void        at_members_committed(uint64_t index, void *ctx);
void        at_members_send(const char *id, const at_buf *b, void *ctx);
void        at_members_other(at_client *c, const at_frame *f, void *ctx);

#endif
