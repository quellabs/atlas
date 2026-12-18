#include "services/constraints.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* The operators, in the order of enum at_constraint_op, and whether each
 * takes a value. */
static const struct {
    const char *name;
    int         value;
} ops[] = {
    { "IS",       1 },
    { "LIKE",     1 },
    { "UNLIKE",   1 },
    { "UNIQUE",   0 },
    { "MAX_PER",  1 },
    { "GROUP_BY", 0 },
};

#define NOPS        (sizeof ops / sizeof *ops)
#define PATTERN_MAX (AT_REGEXP_MAX_PATTERN - 4) /* room for ^( and )$ */

/* A constraint being read, and where to report what is wrong with it. */
typedef struct {
    at_constraint *c;
    const char    *service;
    size_t         number; /* counted from 1 */
    char          *error;
    size_t         size;
} reader;

/**
 * Names an operator.
 * @param op  an at_constraint_op
 * @return    its name, as in the file
 */
const char *at_constraint_op_name(int op) {
    return op >= 0 && (size_t)op < NOPS ? ops[op].name : "?";
}

/**
 * Reports what is wrong with a constraint.
 * @param r    the reader
 * @param why  what is wrong
 * @return     0
 */
static int wrong(const reader *r, const char *why) {
    snprintf(r->error, r->size, "service \"%s\": constraint %zu %s", r->service, r->number, why);
    return 0;
}

/**
 * Reads the value of a constraint: a pattern is compiled to match the whole
 * value of a field, and a maximum must be a number.
 * @param r  the reader
 * @return   nonzero if it is valid
 */
static int read_value(const reader *r) {
    at_constraint *c = r->c;
    if (c->op == AT_MAX_PER) {
        char *end = NULL;
        long  max = strtol(c->value, &end, 10);
        c->max    = (uint32_t)max;
        return *c->value && !*end && max >= 1 && max <= 1000 ? 1 : wrong(r, "needs a number of copies from 1 to 1000, as text, such as \"2\"");
    }
    if (c->op != AT_LIKE && c->op != AT_UNLIKE) {
        return 1;
    }

    /* The whole value, as Marathon does, and not a part of it. */
    char pattern[AT_REGEXP_MAX_PATTERN + 1];
    snprintf(pattern, sizeof pattern, "^(%s)$", c->value);
    const char *err = at_regexp_compile(&c->re, pattern);
    if (err) {
        char why[256];
        snprintf(why, sizeof why, "has a pattern that is not valid: %s", err);
        return wrong(r, why);
    }
    return 1;
}

/**
 * Reads one constraint: [field, operator] or [field, operator, value].
 * @param r  the reader
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_one(const reader *r, yyjson_val *v) {
    at_constraint *c = r->c;
    size_t         n = yyjson_arr_size(v);
    for (size_t i = 0; i < n; i++) {
        if (!yyjson_is_str(yyjson_arr_get(v, i))) {
            return wrong(r, "is not a list of texts, such as [\"rack\", \"UNIQUE\"]");
        }
    }
    if (!yyjson_is_arr(v) || n < 2 || n > 3) {
        return wrong(r, "is not [field, operator] or [field, operator, value]");
    }

    c->field = yyjson_get_str(yyjson_arr_get(v, 0));
    c->value = n == 3 ? yyjson_get_str(yyjson_arr_get(v, 2)) : NULL;
    if (!at_id_valid(c->field)) {
        return wrong(r, "has a field that is not node, os, arch or the name of an attribute");
    }

    /* The operator, and a value if and only if it takes one. */
    const char *op = yyjson_get_str(yyjson_arr_get(v, 1));
    for (c->op = 0; (size_t)c->op < NOPS && strcmp(ops[c->op].name, op) != 0; c->op++) {
    }
    if ((size_t)c->op == NOPS) {
        return wrong(r, "has an operator that is not IS, LIKE, UNLIKE, UNIQUE, MAX_PER or GROUP_BY");
    }
    if (ops[c->op].value != (n == 3) || (c->value && (!*c->value || strlen(c->value) > PATTERN_MAX))) {
        return wrong(r, ops[c->op].value ? "needs a value, of up to 250 characters" : "takes no value");
    }

    c->max = c->op == AT_UNIQUE ? 1 : 0;
    return read_value(r);
}

/**
 * Reads the constraints of a service, if it has any.
 * @param v        the JSON value, or NULL
 * @param out      set to the constraints, to be freed with at_constraints_free
 * @param n        set to how many
 * @param service  the service's name
 * @param error    set to what is wrong
 * @param size     room in error
 * @return         nonzero if they are valid
 */
int at_constraints_read(yyjson_val *v, at_constraint **out, uint32_t *n, const char *service, char *error, size_t size) {
    *out = NULL;
    *n   = 0;
    if (!v) {
        return 1;
    }
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) > AT_CONSTRAINTS_MAX) {
        snprintf(error, size, "service \"%s\": \"constraints\" is not a list of up to %d constraints", service, AT_CONSTRAINTS_MAX);
        return 0;
    }

    /* yyjson's text stays as long as the services do. */
    *out = at_xcalloc(yyjson_arr_size(v) + 1, sizeof **out);

    size_t      i, max;
    yyjson_val *item;
    yyjson_arr_foreach(v, i, max, item) {
        reader r = { &(*out)[*n], service, i + 1, error, size };
        (*n)++;
        if (!read_one(&r, item)) {
            return 0;
        }
    }
    return 1;
}

/**
 * Frees constraints.
 * @param c  the constraints, or NULL
 * @param n  how many
 */
void at_constraints_free(at_constraint *c, uint32_t n) {
    for (uint32_t i = 0; c && i < n; i++) {
        at_regexp_free(c[i].re);
    }
    free(c);
}

/**
 * Finds the value of a field on a node.
 * @param n      the node
 * @param field  node, os, arch or the name of an attribute
 * @return       the value, or NULL if the node has none
 */
const char *at_constraint_value(const at_node_info *n, const char *field) {
    size_t len = strlen(field);
    if (strcmp(field, "node") == 0) {
        return n->id;
    }
    if (strcmp(field, "os") == 0 || strcmp(field, "arch") == 0) {
        return field[0] == 'o' ? n->os : n->arch;
    }

    /* An attribute is "name=value". */
    for (uint32_t i = 0; i < n->nattributes; i++) {
        if (strncmp(n->attributes[i], field, len) == 0 && n->attributes[i][len] == '=') {
            return n->attributes[i] + len + 1;
        }
    }
    return NULL;
}

/**
 * Checks whether a node passes a constraint by its value alone, not counting
 * copies: UNIQUE, MAX_PER and GROUP_BY only need it to have the field.
 * @param c  the constraint
 * @param n  the node
 * @return   nonzero if it does
 */
int at_constraint_admits(const at_constraint *c, const at_node_info *n) {
    const char *value = at_constraint_value(n, c->field);
    if (c->op == AT_UNLIKE) {
        return !value || !at_regexp_match(c->re, value);
    }
    if (!value) {
        return 0;
    }

    if (c->op == AT_IS) {
        return strcmp(value, c->value) == 0;
    }
    return c->op != AT_LIKE || at_regexp_match(c->re, value);
}

/**
 * Writes a constraint as people read it, such as "disk IS ssd".
 * @param c     the constraint
 * @param out   set to the text
 * @param size  room in out
 */
void at_constraint_describe(const at_constraint *c, char *out, size_t size) {
    snprintf(out, size, "%s %s%s%s", c->field, at_constraint_op_name(c->op), c->value ? " " : "", c->value ? c->value : "");
}
