/* Which instance of the cluster a manager that uses the API belongs to,
 * whether a master may lead it, and where the masters are (docs/managers.md).
 * It keeps them in cluster.json.
 *
 * A manager keeps the instance and the generation it last accepted. A master
 * says which instance it leads, of which generation, and the instances that
 * it came from: their statements were checked by the masters, so a manager
 * need not check them itself. Another instance counts only if that history
 * passes through the manager's own: a higher generation alone does not.
 *
 * The masters' API addresses are what one of them said last: where the
 * manager looks for the leader when the master it was given does not answer. */
#ifndef ATLAS_IDENTITY_H
#define ATLAS_IDENTITY_H

#include "atlas/msg.h"

#include <stddef.h>
#include <stdint.h>

typedef char at_master_addr[AT_ADDR_MAX + 1]; /* a master's API address */

typedef struct {
    uint64_t       instance; /* 0 = none yet */
    uint64_t       generation;
    at_master_addr masters[AT_MAX_MASTERS];
    size_t         nmasters;
} at_identity;

int at_identity_check(const at_identity *have, uint64_t instance, uint64_t generation, const uint64_t *history, size_t n, char *why, size_t size);
int at_identity_load(at_identity *out, const char *path, char *why, size_t size);
int at_identity_save(const at_identity *in, const char *path);

#endif
