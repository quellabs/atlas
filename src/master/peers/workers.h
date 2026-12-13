/* The workers that are connected: what they report, and what we tell them to
 * do with their tasks. A worker's report makes its node up, unless the node
 * has to join a recovered instance first: see recovery/joining.h. A node whose
 * worker has been away for too long is lost. */
#ifndef ATLAS_WORKERS_H
#define ATLAS_WORKERS_H

#include "core/cluster.h"
#include "master/peers/peers.h"

int  at_workers_message(at_link *l, const at_frame *f, at_arena *arena);
void at_workers_start(const at_cluster_task *t);
void at_workers_stop(const at_cluster_task *t);
void at_workers_answer(const char *node, const at_task_status *s);
void at_workers_joined(const char *node);
void at_workers_find_lost(uint64_t now, uint64_t lost_ms);

#endif
