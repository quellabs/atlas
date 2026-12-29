/* Blocks of certificates that admins sign with their own keys, and the block
 * history that a recovery starts from. See docs/recovery.md.
 *
 * The masters own the blocks. Workers keep a copy, for each ID the last block:
 * to refuse a master whose certificate is blocked, and so that a recovery can
 * put the history together again when all masters are lost. */
#ifndef ATLAS_BLOCK_H
#define ATLAS_BLOCK_H

#include "atlas/msg.h"
#include "net/tls.h"

#define AT_CLOCK_MAX 3600 /* seconds that the clock of an admin may differ from a master's */

int            at_cert_hash(const at_cert *c, uint8_t hash[AT_HASH]);
int            at_cert_read(const char *dir, at_buf *out);
int            at_block_hash(const at_block *b, uint8_t hash[AT_HASH]);
int            at_block_sign(at_block *b, const at_cert *cert, const char *dir, uint8_t signature[AT_MAX_SIGNATURE]);
const at_cert *at_block_cert(const at_block_set *s, const at_block *b);
int            at_block_check(at_tls *tls, const char *cluster, const at_block *b, const at_cert *cert, at_signer *who);
int            at_block_in_time(const at_block *b, const at_signer *who, uint64_t now);
int            at_block_set_hash(const at_block_set *s, uint8_t hash[AT_HASH]);
int            at_block_set_fits(const at_block_set *s);
int            at_block_history(at_tls *tls, const char *cluster, const at_block_set *sets, size_t n, uint64_t now, at_block_set *out, uint32_t *records);
int            at_block_set_blocks(const at_block_set *s, const char *id, uint64_t made);
void           at_block_set_free(at_block_set *s);
int            at_block_refuses(at_tls *tls, const char *cluster, const at_buf *kept, const char *id, uint64_t made, uint64_t now);
int            at_block_lift(at_tls *tls, const char *cluster, const at_buf *kept, const at_buf *brought, const char *id, uint64_t made, uint64_t now, at_buf *out);

#endif
