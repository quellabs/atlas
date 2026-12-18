/* Passwords that the masters ask for with a key, and keep for a while:
 * Amazon's, which work for twelve hours (net/aws.h). A master asks Amazon
 * when one is wanted and it has none, or one that is six hours old; those who
 * want one meanwhile wait for it. Passwords are kept in memory only: a master
 * that starts asks again. */
#ifndef ATLAS_PASSWORDS_H
#define ATLAS_PASSWORDS_H

#include "atlas/msg.h"

/* Called once: with a login of a username and a password, or with NULL and
 * why there is none. */
typedef void (*at_passwords_done)(const at_login *login, const char *why, void *ctx);

void at_passwords_get(const at_login *key, at_passwords_done done, void *ctx);
void at_passwords_stop(void);
void at_passwords_free(void);

#endif
