/* Recovering a cluster that no master leads any more, as an admin says with a
 * statement that the CA signed. While no master leads, we listen to what
 * workers say about themselves; an admin asks for that census, and then
 * starts a new instance of the cluster of which we are the only master. See
 * docs/recovery.md. */
#ifndef ATLAS_RECOVER_H
#define ATLAS_RECOVER_H

#include "master/peers/peers.h"
#include "master/state/record.h"

void at_recover_listen(const at_peer *p);
void at_recover_census(const at_link *l, const at_frame *f);
int  at_recover_start(const at_link *l, const at_frame *f, at_arena *arena);
void at_recover_end(const at_link *l, const at_frame *f);
void at_recover_apply(const at_record *r);
void at_recover_applied(const at_record *r);
void at_recover_reset(int leading);

#endif
