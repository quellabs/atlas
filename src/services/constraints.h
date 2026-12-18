/* The constraints of a service: on which nodes its copies may run, and how
 * they are spread over them, by the nodes' attributes (docs/services.md).
 *
 *   "constraints": [["disk", "IS", "ssd"], ["rack", "UNIQUE"]]
 *
 * A field is node, os, arch or an attribute that a worker's settings give.
 * A node without the field passes only UNLIKE. */
#ifndef ATLAS_CONSTRAINTS_H
#define ATLAS_CONSTRAINTS_H

#include "atlas/msg.h"

#include <regexp.h>

#define AT_CONSTRAINTS_MAX 32 /* of a service */

enum at_constraint_op {
    AT_IS,       /* the value is this */
    AT_LIKE,     /* the whole value matches this pattern */
    AT_UNLIKE,   /* the value does not match it, or the node has none */
    AT_UNIQUE,   /* at most one copy per value */
    AT_MAX_PER,  /* at most this many copies per value */
    AT_GROUP_BY, /* spread the copies evenly over the values */
};

typedef struct {
    const char *field;
    int         op;    /* enum at_constraint_op */
    const char *value; /* as written: the text, pattern or number; or NULL */
    at_regexp  *re;    /* for LIKE and UNLIKE */
    uint32_t    max;   /* for MAX_PER; 1 for UNIQUE */
} at_constraint;

struct yyjson_val;
int  at_constraints_read(struct yyjson_val *v, at_constraint **out, uint32_t *n, const char *service, char *error, size_t size);
void at_constraints_free(at_constraint *c, uint32_t n);

const char *at_constraint_op_name(int op);
const char *at_constraint_value(const at_node_info *n, const char *field);
int         at_constraint_admits(const at_constraint *c, const at_node_info *n);
void        at_constraint_describe(const at_constraint *c, char *out, size_t size);

#endif
