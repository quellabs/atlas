#include "core/json.h"

#include "core/util.h"
#include "core/view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* ---- a task ---- */

/**
 * Reports that part of a task is not valid.
 * @param r    the reader
 * @param key  the part
 * @return     0
 */
static int bad(const at_task_reader *r, const char *key) {
    snprintf(r->error, r->size, "%s \"%s\": \"%s\" is not valid", r->kind, r->name, key);
    return 0;
}

/**
 * Reads how much CPU a task needs.
 * @param r  the reader
 * @param v  the JSON value, a number or text
 * @return   nonzero if it is valid
 */
static int read_cpu(const at_task_reader *r, yyjson_val *v) {
    char        number[32];
    const char *text = yyjson_get_str(v);
    if (yyjson_is_num(v)) {
        snprintf(number, sizeof number, "%.17g", yyjson_get_num(v)); /* every digit of a double */
        text = number;
    }

    r->task->resources.cpu_milli = text ? at_parse_cpu(text) : 0;
    return r->task->resources.cpu_milli ? 1 : bad(r, "cpu");
}

/**
 * Reads the arguments of a task.
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_args(const at_task_reader *r, yyjson_val *v) {
    at_task *t = r->task;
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
 * Reads the environment of a task.
 * @param r  the reader
 * @param v  the JSON value, an object of text
 * @return   nonzero if it is valid
 */
static int read_env(const at_task_reader *r, yyjson_val *v) {
    at_task *t = r->task;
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
 * Reads the ports of a task.
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_ports(const at_task_reader *r, yyjson_val *v) {
    at_task *t = r->task;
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
 * Reads the mounts of a task.
 * @param r  the reader
 * @param v  the JSON value, an array of text
 * @return   nonzero if it is valid
 */
static int read_mounts(const at_task_reader *r, yyjson_val *v) {
    at_task *t = r->task;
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

        /* No two mounts may have the same path in the container. */
        for (uint32_t k = 0; k + 1 < t->nmounts; k++) {
            if (strcmp(t->mounts[k].path, t->mounts[t->nmounts - 1].path) == 0) {
                return bad(r, "mounts");
            }
        }
    }
    return 1;
}

/**
 * Reads how long a task gets to stop.
 * @param r  the reader
 * @param v  the JSON value, a whole number of seconds
 * @return   nonzero if it is valid
 */
static int read_stop_timeout(const at_task_reader *r, yyjson_val *v) {
    uint64_t seconds = yyjson_get_uint(v);
    if (!yyjson_is_uint(v) || !seconds || seconds > AT_MAX_STOP_MS / 1000) {
        return bad(r, "stop_timeout");
    }
    r->task->stop_ms = (uint32_t)seconds * 1000;
    return 1;
}

/**
 * Reads the command of a task's health check: text for a shell, or an array
 * with a program and its arguments.
 * @param r  the reader
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_check(const at_task_reader *r, yyjson_val *v) {
    at_task *t = r->task;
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
 * Reads the health check of a task.
 * @param r  the reader
 * @param v  the JSON value: the command, or an object
 * @return   nonzero if it is valid
 */
static int read_health(const at_task_reader *r, yyjson_val *v) {
    at_task *t  = r->task;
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

    /* Settings without a command are not a health check. */
    return t->ncheck ? 1 : bad(r, "health");
}

/**
 * Reads how much memory a task needs.
 * @param r  the reader
 * @param v  the JSON value: text, or a number of bytes
 * @return   nonzero if it is valid
 */
static int read_memory(const at_task_reader *r, yyjson_val *v) {
    const char *text          = yyjson_get_str(v);
    r->task->resources.memory = text ? at_parse_memory(text) : yyjson_get_uint(v);
    return r->task->resources.memory >= AT_MIN_MEMORY ? 1 : bad(r, "memory");
}

/**
 * Reads which image a task runs.
 * @param r  the reader
 * @param v  the JSON value, text
 * @return   nonzero if it is valid
 */
static int read_image(const at_task_reader *r, yyjson_val *v) {
    r->task->image = yyjson_get_str(v);
    return r->task->image && *r->task->image ? 1 : bad(r, "image");
}

/**
 * Reads one key of a task.
 * @param r       the reader
 * @param key     the key
 * @param v       its value
 * @param others  the keys that are not for us, with NULL at the end
 * @return        nonzero if it is valid
 */
static int read_key(const at_task_reader *r, const char *key, yyjson_val *v, const char *const *others) {
    struct key_reader {
        const char *key;
        int         (*read)(const at_task_reader *r, yyjson_val *v);
    };
    static const struct key_reader keys[] = {
        { "image",        read_image        },
        { "cpu",          read_cpu          },
        { "memory",       read_memory       },
        { "args",         read_args         },
        { "env",          read_env          },
        { "ports",        read_ports        },
        { "mounts",       read_mounts       },
        { "stop_timeout", read_stop_timeout },
        { "health",       read_health       },
    };

    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        if (strcmp(key, keys[i].key) == 0) {
            return keys[i].read(r, v);
        }
    }
    for (; *others; others++) {
        if (strcmp(key, *others) == 0) {
            return 1;
        }
    }
    snprintf(r->error, r->size, "%s \"%s\": there is no setting \"%s\"", r->kind, r->name, key);
    return 0;
}

/**
 * Checks whether a task can be claimed. Its text may be too long.
 * @param t  the task
 * @return   nonzero if it can
 */
static int claimable(const at_task *t) {
    at_placement p     = { "node", *t };
    at_claim     claim = { 1, &p, NULL, 1, 0 };
    at_buf       b     = { 0 };
    p.task.id          = "task";

    int ok = at_encode_claim(&b, &claim) == AT_OK;
    at_buf_free(&b);
    return ok;
}

/**
 * Reads a task, as people write it. What is read stays in the JSON document,
 * and is to be released, also after an error.
 * @param r       where to; its task has a group, and is empty otherwise
 * @param v       the JSON value, an object
 * @param others  the keys in it that are not for us, with NULL at the end
 * @return        nonzero if it is valid
 */
int at_task_read(const at_task_reader *r, yyjson_val *v, const char *const *others) {
    r->task->resources.cpu_milli = 100;
    r->task->resources.memory    = 64u << 20;

    size_t      i, n;
    yyjson_val *key, *value;
    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        if (yyjson_obj_get(v, name) != value) { /* it is there twice */
            return bad(r, name);
        }
        if (!read_key(r, name, value, others)) {
            return 0;
        }
    }

    if (!r->task->image) {
        snprintf(r->error, r->size, "%s \"%s\" has no \"image\"", r->kind, r->name);
        return 0;
    }
    if (!claimable(r->task)) {
        snprintf(r->error, r->size, "%s \"%s\": some of its text is too long", r->kind, r->name);
        return 0;
    }
    return 1;
}

/**
 * Releases what at_task_read has made for a task.
 * @param t  the task
 */
void at_task_release(at_task *t) {
    for (uint32_t k = 0; k < t->nenv; k++) {
        free((char *)(uintptr_t)t->env[k]);
    }
    free(t->env);
    free(t->args);
    free(t->check);
    free(t->ports);
    at_mounts_free(t->mounts, t->nmounts);
}

/* ---- a node ---- */

/* ---- writing a task ---- */

/**
 * Writes a port as a claim has it, such as "8080:80" or "53:53/udp/local".
 * @param p    the port
 * @param out  set to the text
 */
void at_json_port_text(const at_port *p, char out[AT_PORT_TEXT]) {
    snprintf(out, AT_PORT_TEXT, "%u:%u%s%s", (unsigned)p->host, (unsigned)p->container, p->protocol == AT_UDP ? "/udp" : "", p->local ? "/local" : "");
}

/**
 * Adds a list of text.
 * @param doc    the JSON
 * @param o      where to add it
 * @param key    its name
 * @param items  the text
 * @param n      how many
 */
static void write_texts(yyjson_mut_doc *doc, yyjson_mut_val *o, const char *key, const char *const *items, uint32_t n) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, o, key);
    for (uint32_t i = 0; i < n; i++) {
        yyjson_mut_arr_add_str(doc, list, items[i]);
    }
}

/**
 * Adds the environment of a task, as an object.
 * @param doc  the JSON
 * @param o    where to add it
 * @param t    the task
 */
static void write_env(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_task *t) {
    yyjson_mut_val *env = yyjson_mut_obj_add_obj(doc, o, "env");
    for (uint32_t i = 0; i < t->nenv; i++) {
        const char *is = strchr(t->env[i], '=');
        if (!is) {
            continue;
        }
        yyjson_mut_obj_add(env, yyjson_mut_strncpy(doc, t->env[i], (size_t)(is - t->env[i])), yyjson_mut_strcpy(doc, is + 1));
    }
}

/**
 * Adds the ports and the mounts of a task, as text.
 * @param doc  the JSON
 * @param o    where to add them
 * @param t    the task
 */
static void write_places(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_task *t) {
    yyjson_mut_val *ports = yyjson_mut_obj_add_arr(doc, o, "ports");
    for (uint32_t i = 0; i < t->nports; i++) {
        char text[AT_PORT_TEXT];
        at_json_port_text(&t->ports[i], text);
        yyjson_mut_arr_add_strcpy(doc, ports, text);
    }

    yyjson_mut_val *mounts = yyjson_mut_obj_add_arr(doc, o, "mounts");
    for (uint32_t i = 0; i < t->nmounts; i++) {
        const at_mount *m = &t->mounts[i];
        char            text[AT_ID_MAX + AT_PATH_MAX + 8];
        snprintf(text, sizeof text, "%s:%s%s", m->volume, m->path, m->read_only ? ":ro" : "");
        yyjson_mut_arr_add_strcpy(doc, mounts, text);
    }
}

/**
 * Adds a task's health check, if it has one.
 * @param doc  the JSON
 * @param o    where to add it
 * @param t    the task
 */
static void write_health(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_task *t) {
    if (!t->ncheck) {
        return;
    }
    yyjson_mut_val *health = yyjson_mut_obj_add_obj(doc, o, "health");
    write_texts(doc, health, "command", t->check, t->ncheck);
    yyjson_mut_obj_add_uint(doc, health, "every", t->check_ms / 1000);
    yyjson_mut_obj_add_uint(doc, health, "grace", t->grace_ms / 1000);
}

/**
 * Writes a task as people write it, which at_task_read reads back the same:
 * what a manager that uses the API puts in a claim.
 * @param doc  the JSON
 * @param o    the object to add it to
 * @param t    the task
 */
void at_task_write(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_task *t) {
    yyjson_mut_obj_add_str(doc, o, "image", t->image);
    yyjson_mut_obj_add_real(doc, o, "cpu", t->resources.cpu_milli / 1000.0);
    yyjson_mut_obj_add_uint(doc, o, "memory", t->resources.memory);
    write_texts(doc, o, "args", t->args, t->nargs);
    write_env(doc, o, t);
    write_places(doc, o, t);

    /* Only what differs from the default. */
    if (t->stop_ms) {
        yyjson_mut_obj_add_uint(doc, o, "stop_timeout", t->stop_ms / 1000);
    }
    write_health(doc, o, t);
}

/**
 * Names how a node is doing.
 * @param status  an at_node_status
 * @return        its name
 */
const char *at_node_status_word(int status) {
    static const char *const names[] = { "", "up", "down", "lost", "removed", "unverified" };
    return status >= AT_NODE_UP && status <= AT_NODE_UNVERIFIED ? names[status] : "";
}

/**
 * Names what the leader knows of a manager.
 * @param status  an at_manager_state
 * @return        "away", "connected" or "removed"; or "" if it is none
 */
const char *at_manager_status_word(int status) {
    static const char *const names[] = { "away", "connected", "removed" };
    return status >= AT_MANAGER_AWAY && status <= AT_MANAGER_REMOVED ? names[status] : "";
}

/**
 * Reads what the leader knows of a manager.
 * @param word  "away", "connected" or "removed"; or NULL
 * @return      the at_manager_state, or -1 if it is none
 */
int at_manager_status_parse(const char *word) {
    for (int status = AT_MANAGER_AWAY; word && status <= AT_MANAGER_REMOVED; status++) {
        if (strcmp(word, at_manager_status_word(status)) == 0) {
            return status;
        }
    }
    return -1;
}

/**
 * Adds the attributes of a node, the volumes that it offers, and its ports
 * that are taken.
 * @param doc  the JSON
 * @param o    where to add them
 * @param n    the node
 */
void at_json_add_offers(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_node_info *n) {
    yyjson_mut_val *attributes = yyjson_mut_obj_add_obj(doc, o, "attributes");
    for (uint32_t i = 0; i < n->nattributes; i++) {
        const char *pair = n->attributes[i], *value = strchr(pair, '=');
        yyjson_mut_obj_add(attributes, yyjson_mut_strncpy(doc, pair, (size_t)(value - pair)), yyjson_mut_strcpy(doc, value + 1));
    }

    yyjson_mut_val *volumes = yyjson_mut_obj_add_arr(doc, o, "volumes");
    for (uint32_t i = 0; i < n->nvolumes; i++) {
        yyjson_mut_arr_add_str(doc, volumes, n->volumes[i]);
    }

    yyjson_mut_val *ports = yyjson_mut_obj_add_arr(doc, o, "ports");
    for (uint32_t i = 0; i < n->nports; i++) {
        char name[AT_PORT_NAME];
        at_view_port_name(&n->ports[i], name);
        yyjson_mut_arr_add_strcpy(doc, ports, name);
    }
}
