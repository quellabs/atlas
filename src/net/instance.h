/* Which instance of a cluster a worker or manager belongs to, and whether a
 * master may lead it. See docs/recovery.md.
 *
 * A cluster has one instance at a time. A recovery makes the next one, with a
 * statement that the CA signs. The statements of an instance, from the first
 * recovery on, are its chain: whoever has one instance can check that another
 * follows it. */
#ifndef ATLAS_INSTANCE_H
#define ATLAS_INSTANCE_H

#include "atlas/msg.h"
#include "atlas/tls.h"

typedef struct at_instance {
    uint64_t     instance;   /* 0 = none */
    uint64_t     generation; /* how many recoveries */
    uint64_t     from;       /* the one before, until our tasks have been taken over; or 0 */
    at_arena     arena;      /* owns the chain */
    at_buf       encoded;    /* which its signatures point into */
    at_recovery *chain;
    uint32_t     nchain;
    /* The masters' addresses, as the cluster last told them: only to find it
     * again. */
    char     (*masters)[AT_ADDR_MAX + 1];
    uint32_t nmasters;
    /* Master: the one master to ask to join again, should it lose its
     * journal, kept current; or "". See docs/setup.md. */
    char master[AT_ADDR_MAX + 1];
    /* Worker: the blocks it keeps, an encoded at_block_set, to refuse a
     * master that is blocked, and in case all masters are lost. See
     * docs/recovery.md. */
    at_buf blocks;
} at_instance;

enum at_instance_answer {
    AT_INSTANCE_SAME,   /* the master leads ours */
    AT_INSTANCE_NEW,    /* it leads another, which we may join: see at_instance_take */
    AT_INSTANCE_REFUSED /* it does not lead ours, nor one that follows it */
};

int at_recovery_hash(const at_recovery *r, uint8_t hash[AT_HASH]);
int at_recovery_sign(at_recovery *r, const char *ca_dir, uint8_t signature[AT_MAX_SIGNATURE]);
int at_recovery_same(const at_recovery *a, const at_recovery *b);
int at_chain_valid(at_tls *tls, const char *cluster, uint64_t instance, uint64_t generation, const at_recovery *chain, uint32_t n);

int  at_instance_check(at_tls *tls, const char *cluster, const at_instance *have, const at_welcome *w, char *why, size_t size);
void at_instance_take(at_instance *have, const at_welcome *w);
void at_instance_set(at_instance *in, uint64_t instance, uint64_t generation, uint64_t from, const at_recovery *chain);
int  at_instance_on_chain(const at_instance *a, const at_instance *b);
int  at_instance_set_masters(at_instance *in, const at_master *list, uint32_t n);
int  at_instance_set_blocks(at_instance *in, const uint8_t *data, size_t len);

int  at_instance_load(at_instance *in, const char *path, char *why, size_t size);
int  at_instance_save(const at_instance *in, const char *path);
int  at_instance_leave(const char *path, char *why, size_t size);
void at_instance_free(at_instance *in);

#endif
