#include "manager/client/inbound.h"

#include "atlas/state.h"
#include "core/json.h"
#include "core/util.h"
#include "manager/lines.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* ---- values ---- */

/**
 * Reads text, which may be missing.
 * @param o    the object
 * @param key  the key
 * @return     the text, or "" if there is none
 */
static const char *text_of(yyjson_val *o, const char *key) {
    const char *s = yyjson_get_str(yyjson_obj_get(o, key));
    return s ? s : "";
}

/**
 * Reads CPUs and memory.
 * @param o    the object
 * @param out  set to them
 */
static void read_resources(yyjson_val *o, at_resources *out) {
    out->cpu_milli = (uint32_t)llround(yyjson_get_num(yyjson_obj_get(o, "cpu")) * 1000.0);
    out->memory    = yyjson_get_uint(yyjson_obj_get(o, "memory"));
}

/**
 * Finds the number that a function names with a word.
 * @param word   the word
 * @param first  the first number, above 0
 * @param last   the last
 * @param name   names a number
 * @return       the number, or 0 if none is named so
 */
static int number_of(const char *word, int first, int last, const char *(*name)(int)) {
    for (int i = first; i <= last; i++) {
        const char *n = name(i);
        if (n && strcmp(n, word) == 0) {
            return i;
        }
    }
    return 0;
}

/**
 * Lists text.
 * @param v  the JSON array
 * @param n  set to how many
 * @return   the text, pointing into the JSON; to be freed
 */
static const char **texts_of(yyjson_val *v, uint32_t *n) {
    size_t       i, max;
    yyjson_val  *item;
    const char **all = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *all);
    *n               = 0;
    yyjson_arr_foreach(v, i, max, item) {
        if (yyjson_is_str(item)) {
            all[(*n)++] = yyjson_get_str(item);
        }
    }
    return all;
}

/* ---- the cluster ---- */

/**
 * Reads the attributes of a node, which the event gives as an object.
 * @param v  the JSON object
 * @param n  set to how many
 * @return   "name=value" for each, to be freed with free_texts
 */
static const char **attributes_of(yyjson_val *v, uint32_t *n) {
    size_t       i, max;
    yyjson_val  *name, *value;
    const char **all = at_xcalloc(yyjson_obj_size(v) + 1, sizeof *all);
    *n               = 0;
    yyjson_obj_foreach(v, i, max, name, value) {
        if (!yyjson_is_str(value) || *n == AT_MAX_ATTRIBUTES) {
            continue;
        }

        /* "name=value", which the caller frees. */
        size_t size = yyjson_get_len(name) + yyjson_get_len(value) + 2;
        char  *pair = at_xcalloc(1, size);
        all[(*n)++] = pair;
        snprintf(pair, size, "%s=%s", yyjson_get_str(name), yyjson_get_str(value));
    }
    return all;
}

/**
 * Frees texts and the list of them.
 * @param texts  the list
 * @param n      how many
 */
static void free_texts(const char **texts, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        free((char *)(uintptr_t)texts[i]);
    }
    free(texts);
}

/**
 * Reads the ports of a node that tasks have, such as "53/udp".
 * @param v  the JSON array
 * @param n  set to how many
 * @return   the ports, to be freed
 */
static at_taken_port *taken_ports(yyjson_val *v, uint32_t *n) {
    uint32_t       count;
    const char   **names = texts_of(v, &count);
    at_taken_port *ports = at_xcalloc(count + 1, sizeof *ports);
    for (*n = 0; *n < count; (*n)++) {
        ports[*n].port     = (uint16_t)strtoul(names[*n], NULL, 10);
        ports[*n].protocol = strstr(names[*n], "/udp") ? AT_UDP : AT_TCP;
    }
    free(names);
    return ports;
}

/**
 * Reads a node. What it has left says what its tasks use.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_node(yyjson_val *o, at_buf *out) {
    at_node_info m = { 0 };
    at_resources left;
    m.id      = text_of(o, "id");
    m.status  = (uint8_t)number_of(text_of(o, "status"), AT_NODE_UP, AT_NODE_UNVERIFIED, at_node_status_word);
    m.os      = text_of(o, "os");
    m.arch    = text_of(o, "arch");
    m.address = text_of(o, "address");

    read_resources(o, &m.total);
    read_resources(yyjson_obj_get(o, "free"), &left);
    m.used.cpu_milli = left.cpu_milli < m.total.cpu_milli ? m.total.cpu_milli - left.cpu_milli : 0;
    m.used.memory    = left.memory < m.total.memory ? m.total.memory - left.memory : 0;
    m.volumes        = texts_of(yyjson_obj_get(o, "volumes"), &m.nvolumes);
    m.ports          = taken_ports(yyjson_obj_get(o, "ports"), &m.nports);
    m.attributes     = attributes_of(yyjson_obj_get(o, "attributes"), &m.nattributes);

    int ok = m.status && at_encode_node_info(out, &m) == AT_OK;
    free_texts(m.attributes, m.nattributes);
    free(m.volumes);
    free(m.ports);
    return ok;
}

/**
 * Reads how a task is doing.
 * @param o    the event's object
 * @param out  set to it
 */
static void read_status(yyjson_val *o, at_task_info *out) {
    static const char *const health[] = { "", "unknown", "good", "bad" };
    const char              *h        = text_of(o, "health");
    out->status.state                 = (uint8_t)number_of(text_of(o, "state"), AT_TASK_CLAIMED, AT_TASK_LOST, at_task_state_name);
    out->status.exit_code             = (int32_t)yyjson_get_int(yyjson_obj_get(o, "exit_code"));
    out->status.message               = text_of(o, "message");
    out->stopping                     = yyjson_get_bool(yyjson_obj_get(o, "stopping"));
    out->doubtful                     = yyjson_get_bool(yyjson_obj_get(o, "doubtful"));
    out->taken_over                   = yyjson_get_bool(yyjson_obj_get(o, "taken_over"));

    /* Without "health", it has no check. */
    out->status.health = AT_HEALTH_UNCHECKED;
    for (uint8_t i = AT_HEALTH_UNKNOWN; *h && i <= AT_HEALTH_BAD; i++) {
        out->status.health = strcmp(h, health[i]) == 0 ? i : out->status.health;
    }
}

/**
 * Reads a task.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_task(yyjson_val *o, at_buf *out) {
    at_task_info m = { 0 };
    uint32_t     n;
    m.status.task.id    = text_of(o, "id");
    m.status.task.owner = text_of(o, "owner");
    m.group             = text_of(o, "group");
    m.node              = text_of(o, "node");
    m.image             = text_of(o, "image");

    read_resources(o, &m.resources);
    read_status(o, &m);

    /* Its ports, written as in a claim. */
    const char **ports = texts_of(yyjson_obj_get(o, "ports"), &n);
    m.ports            = at_xcalloc(n + 1, sizeof *m.ports);
    for (uint32_t i = 0; i < n; i++) {
        m.nports += at_parse_port(ports[i], &m.ports[m.nports]) ? 1 : 0;
    }

    int ok = m.status.state && at_encode_task_info(out, &m) == AT_OK;
    free(ports);
    free(m.ports);
    return ok;
}

/**
 * Reads whether the cluster is being recovered.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_recovery(yyjson_val *o, at_buf *out) {
    at_recovery_state m = { yyjson_get_uint(yyjson_obj_get(o, "generation")), strcmp(text_of(o, "state"), "recovering") == 0 };
    return at_encode_recovery_state(out, &m) == AT_OK;
}

/**
 * Reads whether a manager is connected, away or removed.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_manager(yyjson_val *o, at_buf *out) {
    int               status = at_manager_status_parse(yyjson_get_str(yyjson_obj_get(o, "status")));
    at_manager_status m      = { text_of(o, "id"), (uint8_t)status };
    return *m.id && status >= 0 && at_encode_manager_status(out, &m) == AT_OK;
}

/* ---- answers ---- */

/**
 * Reads what became of a claim. Its ID is the number it was made with.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_claim(yyjson_val *o, at_buf *out) {
    at_claim_result m      = { 0 };
    yyjson_val     *reason = yyjson_obj_get(o, "reason");
    m.seq                  = yyjson_get_uint(yyjson_obj_get(o, "id"));
    m.message              = text_of(o, "message");
    if (reason) {
        int code = number_of(yyjson_get_str(reason) ? yyjson_get_str(reason) : "", 1, AT_CLAIM_CODES - 1, at_claim_reason);
        m.code   = (uint8_t)(code ? code : AT_CLAIM_NO_FIT);
    }
    return m.seq && at_encode_claim_result(out, &m) == AT_OK;
}

/**
 * Reads what a task has written, or why that is not known.
 * @param o    the event's object
 * @param out  set to the message
 * @return     nonzero if it is valid
 */
static int read_log(yyjson_val *o, at_buf *out) {
    yyjson_val  *text = yyjson_obj_get(o, "text");
    yyjson_val  *why  = text ? text : yyjson_obj_get(o, "error");
    at_log_lines m    = { text != NULL, (const uint8_t *)yyjson_get_str(why), (uint32_t)yyjson_get_len(why) };
    return why && at_encode_log_lines(out, &m) == AT_OK;
}

/* An event, and how it becomes a message. */
typedef struct {
    const char *key;
    uint16_t    type;
    int         (*read)(yyjson_val *v, at_buf *out);
} event_kind;

/**
 * Reads that everything has been told: a session says so with SYNCED.
 * @param v    not used
 * @param out  set to the message
 * @return     nonzero
 */
static int read_ready(yyjson_val *v, at_buf *out) {
    at_synced m = { 0 };
    (void)v;
    return at_encode_synced(out, &m) == AT_OK;
}

/**
 * Reads the manager's document. The message names the manager, which the
 * event leaves out.
 * @param root  the event
 * @param id    the manager's ID
 * @param type  set to the message type
 * @param out   set to the message
 * @return      nonzero if it is one, and valid
 */
static int read_text(yyjson_val *root, const char *id, uint16_t *type, at_buf *out) {
    yyjson_val *v = yyjson_obj_get(root, "document");
    *type         = AT_MSG_DOCUMENT;

    at_document m = { id, (const uint8_t *)yyjson_get_str(v), (uint32_t)yyjson_get_len(v) };
    return yyjson_is_str(v) && at_encode_document(out, &m) == AT_OK;
}

/**
 * Turns an event into the message that a session would have brought. Events
 * that are about the stream itself, such as "subscribed", are not for this.
 * @param root  the event: an object with one key
 * @param id    the manager's ID, which its document is named after
 * @param type  set to the message type
 * @param out   set to the message
 * @return      nonzero if it is one, and valid
 */
int at_inbound_event(yyjson_val *root, const char *id, uint16_t *type, at_buf *out) {
    static const event_kind events[] = {
        { "node",     AT_MSG_NODE,           read_node     },
        { "task",     AT_MSG_TASK,           read_task     },
        { "manager",  AT_MSG_MANAGER_STATUS, read_manager  },
        { "recovery", AT_MSG_RECOVERY,       read_recovery },
        { "claim",    AT_MSG_CLAIM_RESULT,   read_claim    },
        { "log",      AT_MSG_LOG,            read_log      },
        { "ready",    AT_MSG_SYNCED,         read_ready    },
    };

    for (size_t i = 0; i < sizeof events / sizeof *events; i++) {
        yyjson_val *v = yyjson_obj_get(root, events[i].key);
        if (v) {
            *type = events[i].type;
            return events[i].read(v, out);
        }
    }
    return read_text(root, id, type, out);
}
