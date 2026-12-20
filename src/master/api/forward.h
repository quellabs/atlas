/* What a follower does with a request of the admins' web page: it passes it
 * on to the leader's manager API, over its own TLS connection with its master
 * certificate, with the account that has logged in in the header
 * Atlas-Account, and answers with what the leader answers. Only the page's state, stopping a task and a task's output go this
 * way; managers are sent to the leader (docs/web.md). */
#ifndef ATLAS_MASTER_FORWARD_H
#define ATLAS_MASTER_FORWARD_H

#include "web/http.h"

void at_forward(at_http_request *r, const char *account);
void at_forward_gone(const at_http_request *r);
void at_forward_stop(void);

#endif
