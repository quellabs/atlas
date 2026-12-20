/* Passwords, scrambled so that they cannot be read back: that takes trying
 * them one by one, which is made slow on purpose. PBKDF2 with HMAC-SHA-256
 * (RFC 8018). A check can go in steps, so that a program with one thread,
 * such as a master, does other work in between. */
#ifndef ATLAS_PASSWORD_H
#define ATLAS_PASSWORD_H

#include <stddef.h>
#include <stdint.h>

#define AT_PASSWORD_MIN  10
#define AT_PASSWORD_MAX  200
#define AT_PASSWORD_HASH 160 /* room for a scrambled one */

typedef struct at_password_check at_password_check;

int  at_password_hash(const char *password, char out[AT_PASSWORD_HASH]);
int  at_password_valid(const char *hash);
void at_password_decoy(char out[AT_PASSWORD_HASH]);

at_password_check *at_password_check_start(const char *hash, const char *password);
int                at_password_check_step(at_password_check *c, unsigned rounds);
void               at_password_check_free(at_password_check *c);

int at_password_derive(const char *password, const uint8_t *salt, size_t salt_len, unsigned rounds, uint8_t out[32]);

#endif
