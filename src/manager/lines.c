#include "manager/lines.h"

#include "atlas/state.h"
#include "core/json.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* ---- to the manager ---- */

/**
 * Begins a line: an object with one key, which says what it is about.
 * @param key  the key
 * @param doc  set to the JSON
 * @return     the object that is its value
 */
yyjson_mut_val *at_line_begin(const char *key, yyjson_mut_doc **doc) {
    *doc                 = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(*doc);
    yyjson_mut_doc_set_root(*doc, root);
    return yyjson_mut_obj_add_obj(*doc, root, key);
}

/**
 * Adds a line to a buffer. It is plain ASCII, so that a program need not know
 * which encoding it is in; text that is not valid is replaced.
 * @param out  the buffer
 * @param doc  the JSON, which is freed
 */
void at_line_end(at_buf *out, yyjson_mut_doc *doc) {
    size_t len;
    char  *text = yyjson_mut_write(doc, YYJSON_WRITE_ESCAPE_UNICODE | YYJSON_WRITE_ALLOW_INVALID_UNICODE, &len);
    if (!text) {
        at_die("out of memory");
    }
    at_buf_add(out, text, len);
    at_buf_add(out, "\n", 1);
    free(text);
    yyjson_mut_doc_free(doc);
}

/**
 * Adds the instances that a cluster's instance came from, from generation 0
 * on, and itself last; in hexadecimal, as JSON numbers cannot hold them.
 * @param doc      the JSON
 * @param o        where to add them
 * @param history  the instances
 * @param n        how many
 */
static void add_history(yyjson_mut_doc *doc, yyjson_mut_val *o, const uint64_t *history, size_t n) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, o, "history");
    for (size_t i = 0; i < n; i++) {
        char hex[17];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)history[i]);
        yyjson_mut_arr_add_strcpy(doc, list, hex);
    }
}

/**
 * Says that a manager has subscribed through the HTTP API, as which instance,
 * and of which instance of the cluster. Everything about the cluster follows.
 * The cluster's instance is in hexadecimal, as JSON numbers cannot hold it.
 * @param out  the buffer
 * @param s    the subscription
 */
void at_line_subscribed(at_buf *out, const at_line_subscription *s) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("subscribed", &doc);
    char            instance[17];
    snprintf(instance, sizeof instance, "%016llx", (unsigned long long)s->instance);
    yyjson_mut_obj_add_str(doc, o, "stream", s->stream);
    yyjson_mut_obj_add_str(doc, o, "id", s->id);
    yyjson_mut_obj_add_uint(doc, o, "epoch", s->epoch);

    yyjson_mut_obj_add_str(doc, o, "cluster", s->cluster);
    yyjson_mut_obj_add_strcpy(doc, o, "instance", instance);
    yyjson_mut_obj_add_uint(doc, o, "generation", s->generation);
    add_history(doc, o, s->history, s->nhistory);
    at_line_end(out, doc);
}

/**
 * Says that the master is still there, when nothing else has been said.
 * @param out  the buffer
 */
void at_line_heartbeat(at_buf *out) {
    yyjson_mut_doc *doc;
    at_line_begin("heartbeat", &doc);
    at_line_end(out, doc);
}

/**
 * Says why something was refused, or why a stream ends.
 * @param out      the buffer
 * @param code     the reason, in a word
 * @param message  for people
 * @param where    the leader's API address, or that of another instance; or NULL
 */
void at_line_error(at_buf *out, const char *code, const char *message, const char *where) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("error", &doc);
    yyjson_mut_obj_add_str(doc, o, "code", code);
    yyjson_mut_obj_add_str(doc, o, "message", message);
    if (where && *where) {
        yyjson_mut_obj_add_str(doc, o, "where", where);
    }
    at_line_end(out, doc);
}

/**
 * Says that this was everything; from here on it is what changes.
 * @param out  the buffer
 */
void at_line_ready(at_buf *out) {
    yyjson_mut_doc *doc;
    at_line_begin("ready", &doc);
    at_line_end(out, doc);
}

/**
 * Says whether the cluster, which was recovered, is still being recovered:
 * claims are refused until it is done.
 * @param out  the buffer
 * @param m    the state
 */
void at_line_recovery(at_buf *out, const at_recovery_state *m) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("recovery", &doc);
    yyjson_mut_obj_add_uint(doc, o, "generation", m->generation);
    yyjson_mut_obj_add_str(doc, o, "state", m->recovering ? "recovering" : "done");
    at_line_end(out, doc);
}

/**
 * Tells whether a manager is connected to the leader, away, or removed.
 * @param out  the buffer
 * @param m    the manager
 */
void at_line_manager(at_buf *out, const at_manager_status *m) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("manager", &doc);
    yyjson_mut_obj_add_str(doc, o, "id", m->id);
    yyjson_mut_obj_add_str(doc, o, "status", at_manager_status_word(m->status));
    at_line_end(out, doc);
}

/**
 * Adds resources. CPUs are a number such as 0.5, and memory is in bytes.
 * @param doc  the JSON
 * @param o    where to add them
 * @param r    the resources
 */
static void add_resources(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_resources *r) {
    yyjson_mut_obj_add_real(doc, o, "cpu", r->cpu_milli / 1000.0);
    yyjson_mut_obj_add_uint(doc, o, "memory", r->memory);
}

/**
 * Tells about a node.
 * @param out  the buffer
 * @param n    the node
 */
void at_line_node(at_buf *out, const at_node_info *n) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("node", &doc);
    yyjson_mut_obj_add_str(doc, o, "id", n->id);
    yyjson_mut_obj_add_str(doc, o, "status", at_node_status_word(n->status));
    yyjson_mut_obj_add_str(doc, o, "os", n->os);
    yyjson_mut_obj_add_str(doc, o, "arch", n->arch);
    add_resources(doc, o, &n->total);

    /* A node may have come back with less than its tasks have. */
    at_resources left = { 0, 0 };
    if (n->used.cpu_milli < n->total.cpu_milli) {
        left.cpu_milli = n->total.cpu_milli - n->used.cpu_milli;
    }
    if (n->used.memory < n->total.memory) {
        left.memory = n->total.memory - n->used.memory;
    }

    add_resources(doc, yyjson_mut_obj_add_obj(doc, o, "free"), &left);
    at_json_add_offers(doc, o, n);
    yyjson_mut_obj_add_str(doc, o, "address", n->address);
    at_line_end(out, doc);
}

/**
 * Adds the ports of a task, written as in a claim.
 * @param doc  the JSON
 * @param o    where to add them
 * @param t    the task
 */
static void add_ports(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_task_info *t) {
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, o, "ports");
    for (uint32_t i = 0; i < t->nports; i++) {
        char text[AT_PORT_TEXT];
        at_json_port_text(&t->ports[i], text);
        yyjson_mut_arr_add_strcpy(doc, list, text);
    }
}

/**
 * Tells about a task.
 * @param out  the buffer
 * @param t    the task
 */
void at_line_task(at_buf *out, const at_task_info *t) {
    static const char *const health[] = { [AT_HEALTH_UNKNOWN] = "unknown", [AT_HEALTH_GOOD] = "good", [AT_HEALTH_BAD] = "bad" };

    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("task", &doc);

    /* What it is. */
    yyjson_mut_obj_add_str(doc, o, "id", t->status.task.id);
    yyjson_mut_obj_add_str(doc, o, "owner", t->status.task.owner);
    yyjson_mut_obj_add_str(doc, o, "group", t->group);
    yyjson_mut_obj_add_str(doc, o, "node", t->node);
    yyjson_mut_obj_add_str(doc, o, "image", t->image);
    add_resources(doc, o, &t->resources);
    add_ports(doc, o, t);

    /* How it is doing. Some fields are there only when they say something. */
    yyjson_mut_obj_add_str(doc, o, "state", at_task_state_name(t->status.state));
    yyjson_mut_obj_add_bool(doc, o, "ended", at_task_final(t->status.state));
    yyjson_mut_obj_add_bool(doc, o, "stopping", t->stopping);
    if (t->doubtful) {
        yyjson_mut_obj_add_bool(doc, o, "doubtful", 1);
    }
    if (t->taken_over) {
        yyjson_mut_obj_add_bool(doc, o, "taken_over", 1);
    }

    if (t->status.state == AT_TASK_EXITED) {
        yyjson_mut_obj_add_int(doc, o, "exit_code", t->status.exit_code);
    }
    if (t->status.health != AT_HEALTH_UNCHECKED) {
        yyjson_mut_obj_add_str(doc, o, "health", health[t->status.health]);
    }
    yyjson_mut_obj_add_str(doc, o, "message", t->status.message);
    at_line_end(out, doc);
}

/**
 * Tells a text.
 * @param out   the buffer
 * @param key   what it is
 * @param text  the text
 * @param len   its length
 */
void at_line_text(at_buf *out, const char *key, const void *text, size_t len) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strn(doc, root, key, len ? text : "", len);
    at_line_end(out, doc);
}

/**
 * Tells what a task has written.
 * @param out   the buffer
 * @param task  the task's ID
 * @param ok    whether that is known
 * @param text  what it has written, or why that is not known
 * @param len   its length
 */
void at_line_log(at_buf *out, const char *task, int ok, const void *text, size_t len) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("log", &doc);
    yyjson_mut_obj_add_str(doc, o, "task", task);
    yyjson_mut_obj_add_strn(doc, o, ok ? "text" : "error", len ? text : "", len);
    at_line_end(out, doc);
}

/**
 * Tells what became of a claim.
 * @param out      the buffer
 * @param id       the claim's ID, as JSON
 * @param reason   why it was refused, in a word, or NULL if it was accepted
 * @param task     the task that this is about, or NULL
 * @param message  the reason in full
 */
void at_line_claim(at_buf *out, const char *id, const char *reason, const char *task, const char *message) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("claim", &doc);
    yyjson_mut_obj_add_val(doc, o, "id", yyjson_mut_rawcpy(doc, id));
    yyjson_mut_obj_add_bool(doc, o, "accepted", !reason);

    /* Only a refusal has a reason, and perhaps a task that it is about. */
    if (reason) {
        yyjson_mut_obj_add_str(doc, o, "reason", reason);
        yyjson_mut_obj_add_str(doc, o, "message", message);
    }
    if (reason && task) {
        yyjson_mut_obj_add_str(doc, o, "task", task);
    }
    at_line_end(out, doc);
}

/**
 * Finds the task that the answer to a claim is about.
 * @param r      the answer
 * @param claim  what it answers
 * @return       the task's ID, or NULL if it is not about one in particular
 */
const char *at_claim_task(const at_claim_result *r, const at_claim *claim) {
    int one = r->code != AT_CLAIM_ACCEPTED && r->code != AT_CLAIM_CONDITION && r->code != AT_CLAIM_FENCED && r->code != AT_CLAIM_UNSEEN && r->code != AT_CLAIM_RECOVERING;
    return one && r->index < claim->nplacements ? claim->placements[r->index].task.id : NULL;
}

/**
 * Says in a word why a claim was refused.
 * @param code  an at_claim_code
 * @return      the word, or NULL if it was accepted
 */
const char *at_claim_reason(int code) {
    static const char *const words[AT_CLAIM_CODES] = {
        [AT_CLAIM_NO_FIT]       = "no_room",
        [AT_CLAIM_UNKNOWN_NODE] = "no_node",
        [AT_CLAIM_DUPLICATE]    = "exists",
        [AT_CLAIM_CONDITION]    = "condition",
        [AT_CLAIM_QUOTA]        = "quota",
        [AT_CLAIM_FENCED]       = "fenced",
        [AT_CLAIM_NO_VOLUME]    = "no_volume",
        [AT_CLAIM_PORT_TAKEN]   = "port_taken",
        [AT_CLAIM_UNSEEN]       = "unseen",
        [AT_CLAIM_RECOVERING]   = "recovering",
    };
    return code > 0 && code < AT_CLAIM_CODES ? words[code] : NULL;
}

/* ---- from the manager ---- */

/**
 * Says what is wrong with a line.
 * @param a     the line
 * @param what  the mistake
 * @return      0
 */
static int wrong(at_ask *a, const char *what) {
    snprintf(a->error, sizeof a->error, "%s", what);
    return 0;
}

/**
 * Looks for a key in a JSON object that does not belong there.
 * @param v      the JSON value
 * @param known  the keys that do, with NULL at the end
 * @return       the first other key, or NULL
 */
static const char *other_key(yyjson_val *v, const char *const *known) {
    size_t      i, n;
    yyjson_val *key, *value;

    /* Look each key up among those that are known. */
    yyjson_obj_foreach(v, i, n, key, value) {
        size_t k = 0;
        while (known[k] && strcmp(known[k], yyjson_get_str(key)) != 0) {
            k++;
        }
        if (!known[k]) {
            return yyjson_get_str(key);
        }
    }
    return NULL;
}

/**
 * Reads a task of a claim.
 * @param a  the claim
 * @param v  the task's JSON value
 * @return   nonzero if it is valid
 */
static int read_task(at_ask *a, yyjson_val *v) {
    static const char *const others[] = { "id", "node", "group", NULL };
    at_placement            *p        = &a->claim.placements[a->claim.nplacements++];
    const char              *group    = yyjson_get_str(yyjson_obj_get(v, "group"));
    p->node                           = yyjson_get_str(yyjson_obj_get(v, "node"));
    p->task.id                        = yyjson_get_str(yyjson_obj_get(v, "id"));
    p->task.group                     = group ? group : "";

    if (!p->task.id || !at_id_valid(p->task.id)) {
        return wrong(a, "a task needs an \"id\", of small letters, digits, dots and dashes");
    }
    if (!p->node || !at_id_valid(p->node)) {
        snprintf(a->error, sizeof a->error, "task \"%s\" needs a \"node\" to run on", p->task.id);
        return 0;
    }
    if ((yyjson_obj_get(v, "group") && !group) || (*p->task.group && !at_id_valid(p->task.group))) {
        snprintf(a->error, sizeof a->error, "task \"%s\": \"group\" is not valid", p->task.id);
        return 0;
    }

    at_task_reader r = { &p->task, "task", p->task.id, a->error, sizeof a->error };
    return at_task_read(&r, v, others);
}

/**
 * Reads the conditions of a claim: groups that may have no task on a node.
 * @param a  the claim
 * @param v  the JSON value, or NULL
 * @return   nonzero if they are valid
 */
static int read_conditions(at_ask *a, yyjson_val *v) {
    static const char *const known[] = { "node", "group", NULL };
    if (v && (!yyjson_is_arr(v) || yyjson_arr_size(v) > AT_MAX_CONDITIONS)) {
        return wrong(a, "\"unless\" is not a list, or too long");
    }

    size_t      i, n;
    yyjson_val *item;
    a->claim.conditions = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *a->claim.conditions);
    yyjson_arr_foreach(v, i, n, item) {
        at_condition *c = &a->claim.conditions[a->claim.nconditions++];
        c->kind         = AT_IF_GROUP_ABSENT;
        c->node         = yyjson_get_str(yyjson_obj_get(item, "node"));
        c->group        = yyjson_get_str(yyjson_obj_get(item, "group"));

        /* It needs a valid node and group, and nothing else. */
        if (!c->node || !at_id_valid(c->node) || !c->group || !at_id_valid(c->group) || other_key(item, known)) {
            return wrong(a, "\"unless\" takes a \"node\" and a \"group\"");
        }
    }
    return 1;
}

/**
 * Reads a claim.
 * @param a  the line
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_claim(at_ask *a, yyjson_val *v) {
    static const char *const known[] = { "id", "tasks", "unless", NULL };
    yyjson_val              *id = yyjson_obj_get(v, "id"), *tasks = yyjson_obj_get(v, "tasks");
    if (!yyjson_is_str(id) && !yyjson_is_num(id)) {
        return wrong(a, "a claim needs an \"id\", to which the answer refers");
    }
    a->id = yyjson_val_write(id, YYJSON_WRITE_ESCAPE_UNICODE, NULL);

    const char *other = other_key(v, known);
    if (other) {
        snprintf(a->error, sizeof a->error, "a claim has no \"%s\"", other);
        return 0;
    }
    if (!yyjson_is_arr(tasks) || !yyjson_arr_size(tasks) || yyjson_arr_size(tasks) > AT_MAX_PLACEMENTS) {
        return wrong(a, "a claim needs \"tasks\": a list, not empty or too long");
    }

    size_t      i, n;
    yyjson_val *item;
    a->claim.placements = at_xcalloc(yyjson_arr_size(tasks), sizeof *a->claim.placements);
    yyjson_arr_foreach(tasks, i, n, item) {
        if (!read_task(a, item)) {
            return 0;
        }
    }
    return read_conditions(a, yyjson_obj_get(v, "unless"));
}

/**
 * Reads which task something is about.
 * @param a  the line
 * @param v  the JSON value, the task's ID
 * @return   nonzero if it is valid
 */
static int read_ref(at_ask *a, yyjson_val *v) {
    a->text = yyjson_get_str(v);
    return a->text && at_id_valid(a->text) ? 1 : wrong(a, "that takes the ID of a task");
}

/**
 * Reads a request for what a task has written.
 * @param a  the line
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_log(at_ask *a, yyjson_val *v) {
    static const char *const known[] = { "task", "lines", NULL };
    yyjson_val              *lines   = yyjson_obj_get(v, "lines");
    uint64_t                 n       = lines ? yyjson_get_uint(lines) : 100;
    if (!n || n > AT_MAX_LOG_LINES || other_key(v, known)) {
        return wrong(a, "\"log\" takes a \"task\", and the number of \"lines\"");
    }
    a->lines = (uint32_t)n;
    return read_ref(a, yyjson_obj_get(v, "task"));
}

/**
 * Reads a document to store.
 * @param a  the line
 * @param v  the JSON value, text
 * @return   nonzero if it is valid
 */
static int read_document(at_ask *a, yyjson_val *v) {
    a->text = yyjson_get_str(v);
    a->len  = yyjson_get_len(v);
    return a->text && a->len && a->len <= AT_MAX_DOCUMENT ? 1 : wrong(a, "a document is a text, not empty or too long");
}

/**
 * Reads what a manager says of itself: any text, also an empty one.
 * @param a  set to it
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_status(at_ask *a, yyjson_val *v) {
    a->text = yyjson_get_str(v);
    a->len  = yyjson_get_len(v);
    return a->text && a->len <= AT_MAX_STATUS ? 1 : wrong(a, "a status is a text, not too long");
}

/* A kind of line, by the key that it has, and how to read it. */
typedef struct {
    const char *key;
    int         kind;
    int         (*read)(at_ask *a, yyjson_val *v);
} ask_kind;

/**
 * Reads a line that a manager has written.
 * @param a     set to what it says; to be freed, also if it is not valid
 * @param text  the line
 * @param len   its length
 * @return      nonzero if it is valid
 */
int at_ask_parse(at_ask *a, const char *text, size_t len) {
    static const ask_kind kinds[] = {
        { "claim",    AT_ASK_CLAIM,    read_claim    },
        { "stop",     AT_ASK_STOP,     read_ref      },
        { "seen",     AT_ASK_SEEN,     read_ref      },
        { "log",      AT_ASK_LOG,      read_log      },
        { "document", AT_ASK_DOCUMENT, read_document },
        { "status",   AT_ASK_STATUS,   read_status   },
    };

    memset(a, 0, sizeof *a);

    a->doc           = yyjson_read_opts((char *)(uintptr_t)text, len, 0, NULL, NULL);
    yyjson_val *root = yyjson_doc_get_root(a->doc);
    if (!a->doc) {
        return wrong(a, "that is not JSON, on a line of its own");
    }
    if (yyjson_obj_size(root) != 1) {
        return wrong(a, "a line is an object with one key");
    }

    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
        yyjson_val *v = yyjson_obj_get(root, kinds[i].key);
        if (!v) {
            continue;
        }
        a->kind = kinds[i].kind;
        return kinds[i].read(a, v);
    }
    return wrong(a, "there is claim, stop, seen, log and document, and no other");
}

/**
 * Frees a line.
 * @param a  the line
 */
void at_ask_free(at_ask *a) {
    for (uint32_t i = 0; i < a->claim.nplacements; i++) {
        at_task_release(&a->claim.placements[i].task);
    }
    free(a->claim.placements);
    free(a->claim.conditions);
    free(a->id);
    yyjson_doc_free(a->doc);
    memset(a, 0, sizeof *a);
}
