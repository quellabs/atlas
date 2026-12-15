/* Which instance of the cluster a manager that uses the API belongs to, and
 * whether a master may lead it (docs/managers.md).
 *
 * A manager keeps the instance and the generation it last accepted. A master
 * says which instance it leads, of which generation, and the instances that
 * it came from: their statements were checked by the masters, so a manager
 * need not check them itself. Another instance counts only if that history
 * passes through the manager's own: a higher generation alone does not. */
#ifndef ATLAS_IDENTITY_H
#define ATLAS_IDENTITY_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t instance; /* 0 = none yet */
    uint64_t generation;
} at_identity;

int at_identity_check(const at_identity *have, uint64_t instance, uint64_t generation, const uint64_t *history, size_t n, char *why, size_t size);
int at_identity_load(at_identity *out, const char *path, char *why, size_t size);
int at_identity_save(const at_identity *in, const char *path);

#endif
