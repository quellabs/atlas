#include "services/spec.h"

#include "core/json.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* The service being read, and where to report what is wrong with it. */
typedef struct {
    at_service *service;
    char       *error;
    size_t      size;
} reader;

/**
 * Adds text to a hash (FNV-1a), including the NUL that ends it.
 * @param hash  the hash so far
 * @param s     the text
 * @return      the hash
 */
static uint32_t hash_text(uint32_t hash, const char *s) {
    do {
        hash = (hash ^ (uint8_t)*s) * 16777619u;
    } while (*s++);
    return hash;
}

/**
 * Adds the parts of a task that came later to its hash. They only count if
 * they are used, so that services without them keep the hash they had.
 * @param hash  the hash so far
 * @param t     the task
 * @return      the hash
 */
static uint32_t hash_more(uint32_t hash, const at_task *t) {
    char number[64];
    for (uint32_t i = 0; i < t->nports; i++) {
        if (!t->ports[i].local) {
            continue;
        }
        snprintf(number, sizeof number, "local %u/%u", (unsigned)t->ports[i].host, (unsigned)t->ports[i].protocol);
        hash = hash_text(hash, number);
    }

    for (uint32_t i = 0; i < t->nmounts; i++) {
        const at_mount *m = &t->mounts[i];
        hash              = hash_text(hash, m->read_only ? "mount read-only" : "mount");
        hash              = hash_text(hash_text(hash, m->volume), m->path);
    }

    if (t->stop_ms) {
        snprintf(number, sizeof number, "stop %u", (unsigned)t->stop_ms);
        hash = hash_text(hash, number);
    }

    for (uint32_t i = 0; i < t->ncheck; i++) {
        hash = hash_text(hash_text(hash, "check"), t->check[i]);
    }
    if (t->ncheck) {
        snprintf(number, sizeof number, "every %u grace %u", (unsigned)t->check_ms, (unsigned)t->grace_ms);
        hash = hash_text(hash, number);
    }
    return hash;
}

/**
 * Computes the hash of a service's task. A different hash makes the supervisor
 * replace every copy, so do not change how it is computed without need.
 * @param s  the service
 */
static void hash_task(at_service *s) {
    const at_task *t    = &s->task;
    uint32_t       hash = hash_text(2166136261u, t->image);
    char           number[64];
    snprintf(number, sizeof number, "cpu %u memory %llu", (unsigned)t->resources.cpu_milli, (unsigned long long)t->resources.memory);
    hash = hash_text(hash, number);

    for (uint32_t i = 0; i < t->nargs; i++) {
        hash = hash_text(hash_text(hash, "arg"), t->args[i]);
    }
    for (uint32_t i = 0; i < t->nenv; i++) {
        hash = hash_text(hash_text(hash, "env"), t->env[i]);
    }
    for (uint32_t i = 0; i < t->nports; i++) {
        const at_port *p = &t->ports[i];
        snprintf(number, sizeof number, "port %u:%u/%u", (unsigned)p->host, (unsigned)p->container, (unsigned)p->protocol);
        hash = hash_text(hash, number);
    }

    /* Then the parts that came later, and the hash as text. */
    hash = hash_more(hash, t);
    if (s->restarted) {
        hash = hash_text(hash_text(hash, "restarted"), s->restarted);
    }

    /* Only if there are any, so that services without them keep their hash. */
    for (uint32_t i = 0; i < s->nconstraints; i++) {
        const at_constraint *c = &s->constraints[i];
        hash                   = hash_text(hash_text(hash_text(hash, "constraint"), c->field), at_constraint_op_name(c->op));
        hash                   = hash_text(hash, c->value ? c->value : "");
    }
    snprintf(s->hash, sizeof s->hash, "%08x", (unsigned)hash);
}

/**
 * Reads how many copies of a service there should be.
 * @param r  the reader
 * @param v  the JSON value, or NULL
 * @return   nonzero if it is valid
 */
static int read_count(const reader *r, yyjson_val *v) {
    r->service->count = v ? (uint32_t)yyjson_get_uint(v) : 1;
    if (v && (!yyjson_is_uint(v) || yyjson_get_uint(v) > AT_COPIES_MAX)) {
        snprintf(r->error, r->size, "service \"%s\": \"count\" is not valid", r->service->task.group);
        return 0;
    }
    return 1;
}

/**
 * Reads whether a copy may be replaced while its node may still run it.
 * @param r  the reader
 * @param v  the JSON value, or NULL
 * @return   nonzero if it is valid
 */
static int read_overlap(const reader *r, yyjson_val *v) {
    r->service->overlap = v ? yyjson_get_bool(v) : 1;
    if (v && !yyjson_is_bool(v)) {
        snprintf(r->error, r->size, "service \"%s\": \"overlap\" is not true or false", r->service->task.group);
        return 0;
    }
    return 1;
}

/**
 * Reads when a service was last restarted: any text, which only has to change.
 * @param r  the reader
 * @param v  the JSON value, or NULL
 * @return   nonzero if it is valid
 */
static int read_restarted(const reader *r, yyjson_val *v) {
    r->service->restarted = yyjson_get_str(v);
    if (v && (!yyjson_is_str(v) || !yyjson_get_len(v) || yyjson_get_len(v) > 64)) {
        snprintf(r->error, r->size, "service \"%s\": \"restarted\" is not a short text", r->service->task.group);
        return 0;
    }
    return 1;
}

/**
 * Reads a service.
 * @param r     the reader
 * @param name  the service's name
 * @param v     its JSON value
 * @return      nonzero if it is valid
 */
static int read_service(const reader *r, const char *name, yyjson_val *v) {
    static const char *const others[] = { "count", "overlap", "restarted", "constraints", NULL };
    if (!at_id_valid(name) || strlen(name) > AT_SERVICE_ID_MAX || !yyjson_is_obj(v)) {
        snprintf(r->error, r->size, "\"%s\" is not a valid name for a service, or it is not an object", name);
        return 0;
    }

    at_service    *s    = r->service;
    at_task_reader task = { &s->task, "service", name, r->error, r->size };
    s->task.group       = name;
    if (!at_task_read(&task, v, others) || !read_count(r, yyjson_obj_get(v, "count")) || !read_overlap(r, yyjson_obj_get(v, "overlap"))) {
        return 0;
    }

    if (!read_restarted(r, yyjson_obj_get(v, "restarted"))) {
        return 0;
    }
    if (!at_constraints_read(yyjson_obj_get(v, "constraints"), &s->constraints, &s->nconstraints, name, r->error, r->size)) {
        return 0;
    }
    hash_task(s);
    return 1;
}

/**
 * Reads all services.
 * @param out    the services, of which the JSON document has been read
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if they are valid
 */
static int read_services(at_services *out, char *error, size_t size) {
    yyjson_val *root = yyjson_doc_get_root(out->doc);
    yyjson_val *list = yyjson_obj_get(root, "services");
    if (yyjson_obj_size(root) != 1 || !yyjson_is_obj(list) || yyjson_obj_size(list) > AT_SERVICES_MAX) {
        snprintf(error, size, "there must be one object, \"services\"");
        return 0;
    }

    size_t      i, n;
    yyjson_val *key, *value;
    out->items = at_xcalloc(yyjson_obj_size(list) + 1, sizeof *out->items);
    yyjson_obj_foreach(list, i, n, key, value) {
        reader      r    = { &out->items[out->n++], error, size };
        const char *name = yyjson_get_str(key);
        if (!read_service(&r, name, value)) {
            return 0;
        }

        /* If yyjson finds another value under this name, it is there twice. */
        if (yyjson_obj_get(list, name) != value) {
            snprintf(error, size, "service \"%s\" is there twice", name);
            return 0;
        }
    }
    return 1;
}

/**
 * Finds the line that a position in a text is on.
 * @param text  the text
 * @param len   its length
 * @param pos   the position, in bytes
 * @return      the line, counted from 1
 */
static size_t line_at(const char *text, size_t len, size_t pos) {
    size_t line = 1;
    for (size_t i = 0; i < pos && i < len; i++) {
        line += text[i] == '\n';
    }
    return line;
}

/**
 * Reads a file of services.
 * @param out    set to the services; to be freed, if the file is valid
 * @param text   the contents of the file
 * @param len    its length
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if the file is valid
 */
int at_services_parse(at_services *out, const char *text, size_t len, char *error, size_t size) {
    memset(out, 0, sizeof *out);

    /* Windows editors may start a file with a byte order mark. */
    if (len >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0) {
        text += 3;
        len -= 3;
    }

    /* yyjson changes the text only if asked to, with a flag. */
    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS;
    yyjson_read_err  e;
    out->doc = yyjson_read_opts((char *)(uintptr_t)text, len, flags, NULL, &e);
    if (!out->doc) {
        snprintf(error, size, "line %zu: %s", line_at(text, len, e.pos), e.msg);
        return 0;
    }

    if (!read_services(out, error, size)) {
        at_services_free(out);
        return 0;
    }
    return 1;
}

/**
 * Frees services.
 * @param s  the services
 */
void at_services_free(at_services *s) {
    for (size_t i = 0; i < s->n; i++) {
        at_task_release(&s->items[i].task);
        at_constraints_free(s->items[i].constraints, s->items[i].nconstraints);
    }
    free(s->items);
    yyjson_doc_free(s->doc);
    memset(s, 0, sizeof *s);
}

/**
 * Finds a service.
 * @param s     the services
 * @param name  its name
 * @return      the service, or NULL
 */
const at_service *at_services_find(const at_services *s, const char *name) {
    for (size_t i = 0; i < s->n; i++) {
        if (strcmp(s->items[i].task.group, name) == 0) {
            return &s->items[i];
        }
    }
    return NULL;
}

/**
 * Tells whether a service may run on a node, by the node's values alone: it
 * passes every constraint, not counting the copies that run.
 * @param s  the service
 * @param n  the node
 * @return   nonzero if it may
 */
int at_services_allows(const at_service *s, const at_node_info *n) {
    for (uint32_t i = 0; i < s->nconstraints; i++) {
        if (!at_constraint_admits(&s->constraints[i], n)) {
            return 0;
        }
    }
    return 1;
}
