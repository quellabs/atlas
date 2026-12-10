#include "services/spec.h"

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
 * Reports that part of a service is not valid.
 *
 * @param r    the reader
 * @param key  the part
 * @return     0
 */
static int bad(const reader *r, const char *key) {
    snprintf(r->error, r->size, "service \"%s\": \"%s\" is not valid", r->service->task.group, key);
    return 0;
}

/**
 * Reads how much CPU a service needs.
 *
 * @param r  the reader
 * @param v  the JSON value, a number or text
 * @return   nonzero if it is valid
 */
static int read_cpu(const reader *r, yyjson_val *v) {
    char        number[32];
    const char *text = yyjson_get_str(v);
    if (yyjson_is_num(v)) {
        snprintf(number, sizeof number, "%g", yyjson_get_num(v));
        text = number;
    }

    r->service->task.resources.cpu_milli = text ? at_parse_cpu(text) : 0;
    return r->service->task.resources.cpu_milli ? 1 : bad(r, "cpu");
}

/**
 * Reads the arguments of a service.
 *
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_args(const reader *r, yyjson_val *v) {
    at_task *t = &r->service->task;
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) > AT_MAX_ARGS) {
        return bad(r, "args");
    }

    size_t      i, n;
    yyjson_val *arg;
    t->args = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *t->args);
    yyjson_arr_foreach(v, i, n, arg) {
        if (!yyjson_is_str(arg)) {
            return bad(r, "args");
        }
        t->args[t->nargs++] = yyjson_get_str(arg);
    }
    return 1;
}

/**
 * Reads the environment of a service.
 *
 * @param r  the reader
 * @param v  the JSON value, an object of text
 * @return   nonzero if it is valid
 */
static int read_env(const reader *r, yyjson_val *v) {
    at_task *t = &r->service->task;
    if (!yyjson_is_obj(v) || yyjson_obj_size(v) > AT_MAX_ENV) {
        return bad(r, "env");
    }

    size_t      i, n;
    yyjson_val *key, *value;
    t->env = at_xcalloc(yyjson_obj_size(v) + 1, sizeof *t->env);
    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name = yyjson_get_str(key), *text = yyjson_get_str(value);
        if (!text || !*name || strchr(name, '=') || yyjson_obj_get(v, name) != value) {
            return bad(r, "env");
        }

        size_t size = strlen(name) + strlen(text) + 2;
        char  *line = at_xcalloc(1, size);
        snprintf(line, size, "%s=%s", name, text);
        t->env[t->nenv++] = line;
    }
    return 1;
}

/**
 * Reads the ports of a service.
 *
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_ports(const reader *r, yyjson_val *v) {
    at_task *t = &r->service->task;
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) > AT_MAX_PORTS) {
        return bad(r, "ports");
    }

    size_t      i, n;
    yyjson_val *item;
    t->ports = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *t->ports);
    yyjson_arr_foreach(v, i, n, item) {
        at_port p;
        if (!yyjson_is_str(item) || !at_parse_port(yyjson_get_str(item), &p)) {
            return bad(r, "ports");
        }

        /* With a port twice, it would fit on no node, ever. */
        for (uint32_t k = 0; k < t->nports; k++) {
            if (t->ports[k].host == p.host && t->ports[k].protocol == p.protocol) {
                return bad(r, "ports");
            }
        }
        t->ports[t->nports++] = p;
    }
    return 1;
}

/**
 * Reads the mounts of a service.
 *
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_mounts(const reader *r, yyjson_val *v) {
    at_task *t = &r->service->task;
    if (!yyjson_is_arr(v) || yyjson_arr_size(v) > AT_MAX_MOUNTS) {
        return bad(r, "mounts");
    }

    size_t      i, n;
    yyjson_val *item;
    t->mounts = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *t->mounts);
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item) || !at_parse_mount(yyjson_get_str(item), &t->mounts[t->nmounts])) {
            return bad(r, "mounts");
        }
        t->nmounts++;
        for (uint32_t k = 0; k + 1 < t->nmounts; k++) {
            if (strcmp(t->mounts[k].path, t->mounts[t->nmounts - 1].path) == 0) {
                return bad(r, "mounts");
            }
        }
    }
    return 1;
}

/**
 * Reads how long a service gets to stop.
 *
 * @param r  the reader
 * @param v  the JSON value, a whole number of seconds
 * @return   nonzero if it is valid
 */
static int read_stop_timeout(const reader *r, yyjson_val *v) {
    uint64_t seconds = yyjson_get_uint(v);
    if (!yyjson_is_uint(v) || !seconds || seconds > AT_MAX_STOP_MS / 1000) {
        return bad(r, "stop_timeout");
    }
    r->service->task.stop_ms = (uint32_t)seconds * 1000;
    return 1;
}

/**
 * Reads the command of a service's health check: text for a shell, or an array
 * with a program and its arguments.
 *
 * @param r  the reader
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_check(const reader *r, yyjson_val *v) {
    at_task *t = &r->service->task;
    if (yyjson_is_str(v) && yyjson_get_len(v)) {
        t->check    = at_xcalloc(3, sizeof *t->check);
        t->check[0] = "/bin/sh";
        t->check[1] = "-c";
        t->check[2] = yyjson_get_str(v);
        t->ncheck   = 3;
        return 1;
    }

    size_t      i, n;
    yyjson_val *arg;
    t->check = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *t->check);
    yyjson_arr_foreach(v, i, n, arg) {
        if (!yyjson_is_str(arg) || t->ncheck == AT_MAX_ARGS) {
            return bad(r, "health");
        }
        t->check[t->ncheck++] = yyjson_get_str(arg);
    }
    return t->ncheck ? 1 : bad(r, "health");
}

/**
 * Reads the health check of a service.
 *
 * @param r  the reader
 * @param v  the JSON value: the command, or an object
 * @return   nonzero if it is valid
 */
static int read_health(const reader *r, yyjson_val *v) {
    at_task *t  = &r->service->task;
    t->check_ms = AT_DEFAULT_CHECK_MS;
    t->grace_ms = AT_DEFAULT_GRACE_MS;
    if (!yyjson_is_obj(v)) {
        return read_check(r, v);
    }

    size_t      i, n;
    yyjson_val *key, *value;
    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name    = yyjson_get_str(key);
        uint64_t    seconds = yyjson_get_uint(value);
        int         is_time = yyjson_is_uint(value) && seconds && seconds <= AT_MAX_CHECK_MS / 1000;
        if (yyjson_obj_get(v, name) != value) { /* it is there twice */
            return bad(r, "health");
        }
        if (strcmp(name, "command") == 0) {
            if (!read_check(r, value)) {
                return 0;
            }
        } else if (strcmp(name, "every") == 0 && is_time) {
            t->check_ms = (uint32_t)seconds * 1000;
        } else if (strcmp(name, "grace") == 0 && is_time) {
            t->grace_ms = (uint32_t)seconds * 1000;
        } else {
            return bad(r, "health");
        }
    }
    return t->ncheck ? 1 : bad(r, "health");
}

/**
 * Reads one key of a service.
 *
 * @param r    the reader
 * @param key  the key
 * @param v    its value
 * @return     nonzero if it is valid
 */
static int read_key(const reader *r, const char *key, yyjson_val *v) {
    at_service *s    = r->service;
    const char *text = yyjson_get_str(v);
    if (strcmp(key, "image") == 0) {
        s->task.image = text;
        return text && *text ? 1 : bad(r, key);
    }
    if (strcmp(key, "count") == 0) {
        s->count = (uint32_t)yyjson_get_uint(v);
        return yyjson_is_uint(v) && yyjson_get_uint(v) <= AT_COPIES_MAX ? 1 : bad(r, key);
    }
    if (strcmp(key, "cpu") == 0) {
        return read_cpu(r, v);
    }
    if (strcmp(key, "memory") == 0) {
        s->task.resources.memory = text ? at_parse_memory(text) : 0;
        return s->task.resources.memory >= AT_MIN_MEMORY ? 1 : bad(r, key);
    }
    if (strcmp(key, "args") == 0) {
        return read_args(r, v);
    }
    if (strcmp(key, "env") == 0) {
        return read_env(r, v);
    }
    if (strcmp(key, "ports") == 0) {
        return read_ports(r, v);
    }
    if (strcmp(key, "mounts") == 0) {
        return read_mounts(r, v);
    }
    if (strcmp(key, "stop_timeout") == 0) {
        return read_stop_timeout(r, v);
    }
    if (strcmp(key, "health") == 0) {
        return read_health(r, v);
    }
    snprintf(r->error, r->size, "service \"%s\": there is no setting \"%s\"", s->task.group, key);
    return 0;
}

/**
 * Adds text to a hash (FNV-1a), including the NUL that ends it.
 *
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
 *
 * @param hash  the hash so far
 * @param t     the task
 * @return      the hash
 */
static uint32_t hash_more(uint32_t hash, const at_task *t) {
    char number[64];
    for (uint32_t i = 0; i < t->nports; i++) {
        if (t->ports[i].local) {
            snprintf(number, sizeof number, "local %u/%u", (unsigned)t->ports[i].host, (unsigned)t->ports[i].protocol);
            hash = hash_text(hash, number);
        }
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
 *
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
    hash = hash_more(hash, t);
    snprintf(s->hash, sizeof s->hash, "%08x", (unsigned)hash);
}

/**
 * Checks whether a service's task can be claimed. Its text may be too long.
 *
 * @param s  the service
 * @return   nonzero if it can
 */
static int claimable(const at_service *s) {
    at_placement p     = { "node", s->task };
    at_claim     claim = { 1, &p, NULL, 1, 0 };
    at_buf       b     = { 0 };
    p.task.id          = "task";

    int ok = at_encode_claim(&b, &claim) == AT_OK;
    at_buf_free(&b);
    return ok;
}

/**
 * Reads the keys of a service.
 *
 * @param r  the reader
 * @param v  the service's JSON value, an object
 * @return   nonzero if they are valid
 */
static int read_keys(const reader *r, yyjson_val *v) {
    size_t      i, n;
    yyjson_val *key, *value;
    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        if (yyjson_obj_get(v, name) != value) { /* it is there twice */
            return bad(r, name);
        }
        if (!read_key(r, name, value)) {
            return 0;
        }
    }
    return 1;
}

/**
 * Reads a service.
 *
 * @param r     the reader
 * @param name  the service's name
 * @param v     its JSON value
 * @return      nonzero if it is valid
 */
static int read_service(const reader *r, const char *name, yyjson_val *v) {
    if (!at_id_valid(name) || strlen(name) > AT_SERVICE_ID_MAX || !yyjson_is_obj(v)) {
        snprintf(r->error, r->size, "\"%s\" is not a valid name for a service, or it is not an object", name);
        return 0;
    }

    at_service *s               = r->service;
    s->count                    = 1;
    s->task.group               = name;
    s->task.resources.cpu_milli = 100;
    s->task.resources.memory    = 64u << 20;
    if (!read_keys(r, v)) {
        return 0;
    }

    if (!s->task.image) {
        snprintf(r->error, r->size, "service \"%s\" has no \"image\"", name);
        return 0;
    }
    if (!claimable(s)) {
        snprintf(r->error, r->size, "service \"%s\": some of its text is too long", name);
        return 0;
    }
    hash_task(s);
    return 1;
}

/**
 * Reads all services.
 *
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
        if (yyjson_obj_get(list, name) != value) {
            snprintf(error, size, "service \"%s\" is there twice", name);
            return 0;
        }
    }
    return 1;
}

/**
 * Reads a file of services.
 *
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
        size_t line = 1;
        for (size_t i = 0; i < e.pos && i < len; i++) {
            line += text[i] == '\n';
        }
        snprintf(error, size, "line %zu: %s", line, e.msg);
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
 *
 * @param s  the services
 */
void at_services_free(at_services *s) {
    for (size_t i = 0; i < s->n; i++) {
        at_task *t = &s->items[i].task;
        for (uint32_t k = 0; k < t->nenv; k++) {
            free((char *)(uintptr_t)t->env[k]);
        }
        free(t->env);
        free(t->args);
        free(t->check);
        free(t->ports);
        at_mounts_free(t->mounts, t->nmounts);
    }
    free(s->items);
    yyjson_doc_free(s->doc);
    memset(s, 0, sizeof *s);
}

/**
 * Finds a service.
 *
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
