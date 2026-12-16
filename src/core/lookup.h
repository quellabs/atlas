/* Looking up where a group of tasks, such as the copies of a service, can be
 * reached: for programs in containers, which ask a master (docs/lookup.md).
 * From the cluster state alone, which every master has, so any of them can
 * answer. The masters do not know what a group means; a group is all there is. */
#ifndef ATLAS_LOOKUP_H
#define ATLAS_LOOKUP_H

#include "core/cluster.h"

#define AT_LOOKUP_PATH   "/api/v1/lookup/"
#define AT_LOOKUP_OWNERS 8 /* managers named when a name is theirs too */

enum at_lookup_result {
    AT_LOOKUP_FOUND,
    AT_LOOKUP_UNKNOWN,   /* no manager runs a group of that name */
    AT_LOOKUP_AMBIGUOUS, /* more than one does */
};

typedef struct {
    int                     result;                   /* enum at_lookup_result */
    const char             *owners[AT_LOOKUP_OWNERS]; /* those whose group it is, as far as there is room */
    size_t                  nowners;
    const at_cluster_task **copies; /* that can be reached, if found */
    size_t                  ncopies;
} at_lookup;

int  at_lookup_parse(const char *url, char name[AT_ID_MAX + 1], char manager[AT_ID_MAX + 1]);
void at_lookup_find(const at_cluster *c, const char *name, const char *manager, at_lookup *out);
void at_lookup_free(at_lookup *l);
int  at_lookup_port_public(const at_port *p);

#endif
