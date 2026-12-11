/* Passwords, scrambled so that they cannot be read back: that takes trying
 * them one by one, which is made slow on purpose. */
#ifndef ATLAS_PASSWORD_H
#define ATLAS_PASSWORD_H

#define AT_PASSWORD_MIN  10
#define AT_PASSWORD_MAX  200
#define AT_PASSWORD_HASH 160 /* room for a scrambled one */

int at_password_hash(const char *password, char out[AT_PASSWORD_HASH]);
int at_password_check(const char *hash, const char *password);

#endif
