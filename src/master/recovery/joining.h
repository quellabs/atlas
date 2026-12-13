/* Workers that join an instance of the cluster that was recovered. A worker's
 * tasks are taken over before its node counts as up, or managers would start
 * them again. One that cannot show where its containers come from waits for
 * an admin to trust it. See docs/recovery.md. */
#ifndef ATLAS_JOINING_H
#define ATLAS_JOINING_H

#include "master/peers/peers.h"

int  at_joining_is_before(uint64_t instance);
int  at_joining_must_wait(at_link *l, const at_node_report *m);
int  at_joining_hold(at_link *l, const at_frame *f, const at_node_report *m);
int  at_joining_record(at_link *l, const at_frame *f, at_arena *arena);
void at_joining_late_blocks(const at_link *l, const at_frame *f);
void at_joining_forget(at_link *l);
int  at_joining_containers(const at_link *l, const at_frame *f, at_arena *arena);
int  at_joining_trust(const at_link *l, const at_frame *f, at_arena *arena);

#endif
