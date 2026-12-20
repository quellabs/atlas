/* The admins' web page, which every master serves at its own address (page.h):
 * what the cluster has and runs, changing services, and stopping any task, as
 * atlas stop does. People log in with an account (sessions.h); a follower
 * passes what the page asks on to the leader's manager API, for that account
 * (forward.h). See docs/web.md. */
#ifndef ATLAS_MASTER_ADMIN_H
#define ATLAS_MASTER_ADMIN_H

#include "web/http.h"

void at_admin_page(at_http_request *r);
int  at_admin_request(at_http_request *r);
void at_admin_error(at_http_request *r, int status, const char *code, const char *message, const char *where);

#endif
