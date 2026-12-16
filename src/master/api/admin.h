/* The admins' web page, which every master serves next to the manager API:
 * what the cluster has and runs, and stopping any task, as atlas stop does.
 * An admin connects with the certificate that atlas uses; a follower passes
 * what the page asks on to the leader (forward.h). See docs/web.md. */
#ifndef ATLAS_MASTER_ADMIN_H
#define ATLAS_MASTER_ADMIN_H

#include "web/http.h"

int  at_admin_request(at_http_request *r);
void at_admin_error(at_http_request *r, int status, const char *code, const char *message, const char *where);

#endif
