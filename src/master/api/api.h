/* The manager API: HTTP on a port of its own, for managers (docs/managers.md).
 *
 * A manager subscribes with a POST, and the answer is a stream of events: what
 * the cluster is, and then what changes, one line of JSON each. Its calls are
 * other POSTs, which name the stream; what becomes of them comes on the
 * stream. Only the leader answers: the others send managers on to it.
 *
 * A subscription is a link, as a session is (master/peers/peers.h): the rest
 * of the master handles a manager the same way, whichever it uses. This
 * module turns what the master sends a link into events, and calls into the
 * messages that the master handles. The same server takes the registrations
 * of processes that are upgraded (master/api/processes.h). */
#ifndef ATLAS_API_H
#define ATLAS_API_H

#include "master/peers/peers.h"
#include "web/http.h"

int  at_api_start(const char *addr);
void at_api_stop(void);
void at_api_error(at_http_request *r, int status, const char *code, const char *message, const char *where);
int  at_api_refuse_old_http(at_http_request *r);

int  at_api_accept(at_link *l, uint64_t epoch);
void at_api_reject(at_link *l, int code, const char *where, const char *message);
void at_api_send(const at_link *l, uint16_t type, uint64_t request, const at_buf *b);
void at_api_address(const at_link *l, char *out, size_t size);

#endif
