/* Logging in to the web page, with the name and password of an account
 * (security/accounts.h). A master keeps the sessions of those who logged in at
 * it in memory, for twelve hours; a session ends when its account is removed.
 * A password is checked a step at a time, between the master's other work, one
 * login after the other; an address that gives wrong passwords waits longer
 * each time. Only with TLS: without, the page asks for nothing. See
 * docs/web.md. */
#ifndef ATLAS_MASTER_SESSIONS_H
#define ATLAS_MASTER_SESSIONS_H

#include "web/http.h"

int  at_sessions_account(const at_http_request *r, char out[64]);
void at_sessions_login(at_http_request *r);
void at_sessions_logout(at_http_request *r);
void at_sessions_gone(const at_http_request *r);
void at_sessions_stop(void);

#endif
