/* How a manager finds the masters when the one it talks with is gone
 * (docs/managers.md): it asks a master for all their API addresses, keeps
 * them, and tries them in turn. The address it was given stays the first way
 * in; the list is only where else to look. */
#ifndef ATLAS_MASTERS_H
#define ATLAS_MASTERS_H

#include "atlas/tls.h"
#include "manager/client/identity.h"

#include <uv.h>

typedef struct at_masters_query at_masters_query;

/* Called once, with the addresses; n is 0 if the master did not tell them.
 * The query is gone after it. */
typedef void at_masters_fn(void *ctx, const at_master_addr *masters, size_t n);

const char       *at_masters_pick(const at_identity *known, const char *given, const char *leader, size_t turn);
at_masters_query *at_masters_ask(uv_loop_t *loop, at_tls *tls, const char *addr, at_masters_fn *done, void *ctx);
void              at_masters_cancel(at_masters_query *q);

#endif
