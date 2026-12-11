/* Logins for registries, the way Docker wants them. */
#ifndef ATLAS_LOGIN_H
#define ATLAS_LOGIN_H

#include "atlas/msg.h"

char *at_login_json(const at_login *l);
char *at_login_header(const at_login *l);

#endif
