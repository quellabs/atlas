/* Managers and admins that watch the cluster: after WATCH they get every node,
 * task and manager, the state of a recovery, and then every change as it
 * happens. A manager also gets its own document. The admins' web page gets
 * the same, as a view (at_watch_view). See docs/network.md. */
#ifndef ATLAS_WATCH_H
#define ATLAS_WATCH_H

#include "core/cluster.h"
#include "core/view.h"
#include "master/peers/peers.h"

void at_watch_start(at_link *l);
void at_watch_view(at_view *v);
void at_watch_node_changed(const at_node *n, void *ctx);
void at_watch_task_changed(const at_cluster_task *t, void *ctx);
void at_watch_recovery(void);
void at_watch_manager(const char *id);
void at_watch_send_document(const at_link *l, uint16_t type, uint64_t request_id, const char *name, const at_stored_document *d);
void at_watch_document_changed(const char *name);

#endif
