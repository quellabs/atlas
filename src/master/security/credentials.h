/* Logins for registries, as admins store them. A worker checks a login before
 * it is stored, if one is connected; the masters keep the logins encrypted,
 * with a key that only they have, and give a worker only the login for the
 * image of one of its tasks. security/logins.h encrypts and finds them. */
#ifndef ATLAS_CREDENTIALS_H
#define ATLAS_CREDENTIALS_H

#include "master/peers/peers.h"

void at_credentials_send_key(const at_link *l);
void at_credentials_send_keys(void);
void at_credentials_stored(uint64_t nonce, int ok);
int  at_credentials_set(at_link *l, const at_frame *f, at_arena *arena);
int  at_credentials_checked(const char *node, const at_frame *f, at_arena *arena);
int  at_credentials_give(const at_link *l, const at_frame *f, at_arena *arena);
void at_credentials_worker_gone(const char *node);

#endif
