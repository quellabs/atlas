/* The processes of supervisors and names managers that have registered with
 * this master, while it leads, to be upgraded (docs/upgrade.md). They use a
 * path of the API of their own, AT_REGISTER_PATH, which is not part of the
 * manager API and gives no rights over tasks.
 *
 * A process is known by the ID of its certificate and its number. It stays
 * known when its registration ends, as away, until the next upgrade begins;
 * nothing of it is saved or replicated. */
#ifndef ATLAS_PROCESSES_H
#define ATLAS_PROCESSES_H

#include "upgrade/rollout.h"
#include "web/http.h"

struct yyjson_val;

void   at_processes_request(at_http_request *r, struct yyjson_val *root);
int    at_processes_gone(const at_http_request *r);
void   at_processes_send_all(const at_buf *b);
void   at_processes_tick(int leading);
void   at_processes_stop(void);
size_t at_processes_list(at_rollout_server *out);
void   at_processes_order(const void *link, const at_buf *program);
void   at_processes_forget(void);

#endif
