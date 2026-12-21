/* The accounts of the web page: each a name with a scrambled password, which
 * admins set with atlas account. They are one of the cluster's documents,
 * AT_ACCOUNTS_DOCUMENT; the password is scrambled on the admin's computer, so
 * the masters never see it. See docs/web.md. */
#ifndef ATLAS_ACCOUNTS_H
#define ATLAS_ACCOUNTS_H

#include "core/cluster.h"
#include "master/peers/peers.h"
#include "net/password.h"

int  at_accounts_set(const at_link *l, const at_frame *f, at_arena *arena);
void at_accounts_list(const at_link *l, const at_frame *f);
void at_accounts_stored(uint64_t nonce, int ok);
int  at_accounts_hash(const char *name, char out[AT_PASSWORD_HASH]);

int at_accounts_change(const at_stored_document *d, const char *name, const char *hash, at_buf *out);
int at_accounts_find(const at_stored_document *d, const char *name, char out[AT_PASSWORD_HASH]);

#endif
