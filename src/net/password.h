/* Passwords, scrambled so that they cannot be read back: that takes trying
 * them one by one, which is made slow on purpose. */
#ifndef ATLAS_PASSWORD_H
#define ATLAS_PASSWORD_H

#include "atlas/msg.h"

#define AT_PASSWORD_MIN  10
#define AT_PASSWORD_MAX  200
#define AT_PASSWORD_HASH 160 /* room for a scrambled one */

int at_password_hash(const char *password, char out[AT_PASSWORD_HASH]);
int at_password_check(const char *hash, const char *password);

/* The name of the document with the password of a supervisor's web page. */
#define AT_PASSWORD_NAME (sizeof AT_PASSWORD_DOCUMENT + 1 + AT_ID_MAX)
void at_password_name(const char *id, char out[AT_PASSWORD_NAME]);
int  at_password_is_name(const char *name);

#endif
