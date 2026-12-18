#include "atlas/msg.h"

#include <stdlib.h>
#include <string.h>

#define MAGIC      0x41544c53u /* "ATLS" */
#define IMAGE_MAX  512
#define STRING_MAX 8192

/* Each message has one function that both encodes and decodes it, so the two
 * directions cannot drift apart. */
typedef struct {
    int            decoding;
    int            err;
    at_buf        *out; /* encoding */
    const uint8_t *in;  /* decoding */
    size_t         left;
    at_arena      *arena;
} codec;

/* ---- memory ---- */

struct at_arena_block {
    struct at_arena_block *next;
    max_align_t            data[];
};

/**
 * Allocates zeroed memory that lives as long as the arena.
 * @param a     the arena
 * @param size  in bytes
 * @return      the memory, or NULL
 */
static void *arena_alloc(at_arena *a, size_t size) {
    struct at_arena_block *b = calloc(1, sizeof *b + size);
    if (!b) {
        return NULL;
    }
    b->next   = a->blocks;
    a->blocks = b;
    return b->data;
}

/**
 * Frees everything in an arena.
 * @param a  the arena
 */
void at_arena_free(at_arena *a) {
    while (a->blocks) {
        struct at_arena_block *b = a->blocks;
        a->blocks                = b->next;
        free(b);
    }
}

/**
 * Frees a buffer.
 * @param b  the buffer
 */
void at_buf_free(at_buf *b) {
    free(b->data);
    memset(b, 0, sizeof *b);
}

/**
 * Notes an error. The first one counts.
 * @param x    the codec
 * @param err  an at_error
 */
static void fail(codec *x, int err) {
    if (!x->err) {
        x->err = err;
    }
}

/**
 * Makes room at the end of what is being encoded.
 * @param x  the codec
 * @param n  how many bytes
 * @return   where to write, or NULL on error
 */
static uint8_t *append(codec *x, size_t n) {
    at_buf *b = x->out;
    if (n > AT_FRAME_MAX_PAYLOAD - b->len) {
        fail(x, AT_ERR_INVALID);
        return NULL;
    }

    /* The buffer doubles until it has room. */
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n) {
            cap *= 2;
        }

        uint8_t *data = realloc(b->data, cap);
        if (!data) {
            fail(x, AT_ERR_NOMEM);
            return NULL;
        }
        b->data = data;
        b->cap  = cap;
    }

    uint8_t *p = b->data + b->len;
    b->len += n;
    return p;
}

/**
 * Takes bytes from what is being decoded.
 * @param x  the codec
 * @param n  how many bytes
 * @return   where to read, or NULL on error
 */
static const uint8_t *take(codec *x, size_t n) {
    if (n > x->left) {
        fail(x, AT_ERR_INVALID);
        return NULL;
    }
    const uint8_t *p = x->in;
    x->in += n;
    x->left -= n;
    return p;
}

/* ---- primitives ---- */

/**
 * Encodes or decodes an integer.
 * @param x      the codec
 * @param v      the value
 * @param bytes  its size
 * @return       the value
 */
static uint64_t x_num(codec *x, uint64_t v, size_t bytes) {
    if (x->err) {
        return v;
    }

    /* Integers are big-endian. */
    if (x->decoding) {
        const uint8_t *p = take(x, bytes);
        if (!p) {
            return 0;
        }
        v = 0;
        for (size_t i = 0; i < bytes; i++) {
            v = (v << 8) | p[i];
        }
        return v;
    }

    uint8_t *p = append(x, bytes);
    if (!p) {
        return v;
    }
    for (size_t i = 0; i < bytes; i++) {
        p[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    }
    return v;
}

/**
 * Encodes or decodes a 16-bit integer.
 * @param x  the codec
 * @param v  the value
 */
static void x_u16(codec *x, uint16_t *v) {
    *v = (uint16_t)x_num(x, *v, 2);
}

/**
 * Encodes or decodes a 32-bit integer.
 * @param x  the codec
 * @param v  the value
 */
static void x_u32(codec *x, uint32_t *v) {
    *v = (uint32_t)x_num(x, *v, 4);
}

/**
 * Encodes or decodes a 64-bit integer.
 * @param x  the codec
 * @param v  the value
 */
static void x_u64(codec *x, uint64_t *v) {
    *v = x_num(x, *v, 8);
}

/**
 * Encodes or decodes a signed 32-bit integer.
 * @param x  the codec
 * @param v  the value
 */
static void x_i32(codec *x, int32_t *v) {
    uint32_t u;
    memcpy(&u, v, sizeof u);
    x_u32(x, &u);
    memcpy(v, &u, sizeof u);
}

/**
 * Encodes or decodes an enum, as one byte.
 * @param x    the codec
 * @param v    the value
 * @param min  the lowest value allowed
 * @param max  the highest
 */
static void x_enum(codec *x, uint8_t *v, uint8_t min, uint8_t max) {
    *v = (uint8_t)x_num(x, *v, 1);
    if (!x->err && (*v < min || *v > max)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Decodes the bytes of a string, after its length, into the arena.
 * @param x    the codec
 * @param s    set to the string
 * @param len  its length
 * @param max  the longest length allowed
 */
static void str_decode(codec *x, const char **s, size_t len, size_t max) {
    /* It may not hold a zero byte. */
    const uint8_t *p = take(x, len);
    if (!p) {
        return;
    }
    if (len > max || (len && memchr(p, 0, len))) {
        fail(x, AT_ERR_INVALID);
        return;
    }

    /* The arena's memory is zeroed, which ends the copy. */
    char *copy = arena_alloc(x->arena, len + 1);
    if (!copy) {
        fail(x, AT_ERR_NOMEM);
        return;
    }
    memcpy(copy, p, len);
    *s = copy;
}

/**
 * Encodes or decodes a string. NULL encodes as "".
 * @param x    the codec
 * @param s    the string
 * @param max  the longest length allowed
 */
static void x_str(codec *x, const char **s, size_t max) {
    if (x->err) {
        return;
    }

    size_t len = 0;
    if (!x->decoding) {
        len = *s ? strlen(*s) : 0;
        if (len > max) {
            fail(x, AT_ERR_INVALID);
            return;
        }
    }

    /* The length comes first, in two bytes. */
    len = (size_t)x_num(x, len, 2);
    if (x->err) {
        return;
    }

    /* Then the bytes, without a zero at the end. */
    if (x->decoding) {
        str_decode(x, s, len, max);
        return;
    }
    uint8_t *p = append(x, len);
    if (p && *s) {
        memcpy(p, *s, len);
    }
}

/**
 * Encodes or decodes text for people.
 * @param x  the codec
 * @param s  the string
 */
static void x_text(codec *x, const char **s) {
    x_str(x, s, AT_TEXT_MAX);
}

/**
 * Checks whether text can be used as an ID.
 * @param id  the text, or NULL
 * @return    nonzero if it can
 */
int at_id_valid(const char *id) {
    if (!id) {
        return 0;
    }

    /* Lower-case letters and digits, and after the first character also
     * dots, underscores and dashes. */
    size_t n = 0;
    for (; id[n]; n++) {
        char c     = id[n];
        int  alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (n >= AT_ID_MAX || !(alnum || (n > 0 && (c == '.' || c == '_' || c == '-')))) {
            return 0;
        }
    }
    return n > 0;
}

/**
 * Checks an attribute of a node, as "name=value": both are IDs, and the name
 * is not one that every node has already: node, os or arch.
 * @param pair  the attribute
 * @return      nonzero if it is valid
 */
int at_attribute_valid(const char *pair) {
    static const char *const reserved[] = { "node", "os", "arch" };
    char                     name[AT_ID_MAX + 1];
    const char              *value = pair ? strchr(pair, '=') : NULL;
    if (!value || (size_t)(value - pair) > AT_ID_MAX || !at_id_valid(value + 1)) {
        return 0;
    }

    memcpy(name, pair, (size_t)(value - pair));
    name[value - pair] = 0;
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; i++) {
        if (strcmp(name, reserved[i]) == 0) {
            return 0;
        }
    }
    return at_id_valid(name);
}

/**
 * Encodes or decodes an ID.
 * @param x  the codec
 * @param s  the string
 */
static void x_id(codec *x, const char **s) {
    x_str(x, s, AT_ID_MAX);
    if (!x->err && !at_id_valid(*s)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes an attribute of a node, as "name=value".
 * @param x  the codec
 * @param s  the attribute
 */
static void x_attribute(codec *x, const char **s) {
    x_str(x, s, 2 * AT_ID_MAX + 1);
    if (!x->err && !at_attribute_valid(*s)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes an ID that may be empty.
 * @param x  the codec
 * @param s  the string
 */
static void x_optional_id(codec *x, const char **s) {
    x_str(x, s, AT_ID_MAX);
    if (!x->err && *s && **s && !at_id_valid(*s)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes the length of a list, and allocates the items when
 * decoding.
 * @param x      the codec
 * @param items  the items, when encoding
 * @param n      number of items, set to 0 after an error
 * @param max    the most allowed
 * @param size   bytes per item
 * @return       the items to loop over
 */
static void *x_list(codec *x, void *items, uint32_t *n, uint32_t max, size_t size) {
    uint32_t count = *n;
    if (!x->decoding && count > max) {
        fail(x, AT_ERR_INVALID);
    }
    count = (uint32_t)x_num(x, count, 2);

    /* Every item takes at least a byte, so a short message cannot cause a large
     * allocation. */
    if (x->decoding && !x->err) {
        items = NULL;
        if (count > max || count > x->left) {
            fail(x, AT_ERR_INVALID);
        } else if (count && !(items = arena_alloc(x->arena, count * size))) {
            fail(x, AT_ERR_NOMEM);
        }
    }
    *n = x->err ? 0 : count;
    return items;
}

/* Encodes or decodes a list in message m, calling each for every item. */
#define X_LIST(x, m, items, count, max, each)                                         \
    do {                                                                              \
        (m)->items = x_list((x), (m)->items, &(m)->count, (max), sizeof *(m)->items); \
        for (uint32_t i_ = 0; !(x)->err && i_ < (m)->count; i_++) {                   \
            each((x), &(m)->items[i_]);                                               \
        }                                                                             \
    } while (0)

/* ---- parts ---- */

/**
 * Encodes or decodes resources.
 * @param x  the codec
 * @param r  the resources
 */
static void x_resources(codec *x, at_resources *r) {
    x_u32(x, &r->cpu_milli);
    x_u64(x, &r->memory);
}

/**
 * Encodes or decodes a port.
 * @param x  the codec
 * @param p  the port
 */
static void x_port(codec *x, at_port *p) {
    x_u16(x, &p->host);
    x_u16(x, &p->container);
    x_enum(x, &p->protocol, AT_TCP, AT_UDP);
    x_enum(x, &p->local, 0, 1);
    if (!x->err && (!p->host || !p->container)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a mount.
 * @param x  the codec
 * @param m  the mount
 */
static void x_mount(codec *x, at_mount *m) {
    x_id(x, &m->volume);
    x_str(x, &m->path, AT_PATH_MAX);
    x_enum(x, &m->read_only, 0, 1);
    if (!x->err && (!m->path || m->path[0] != '/' || !m->path[1])) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a long string, such as an argument.
 * @param x  the codec
 * @param s  the string
 */
static void x_string(codec *x, const char **s) {
    x_str(x, s, STRING_MAX);
}

/**
 * Encodes or decodes a reference to a task.
 * @param x  the codec
 * @param t  the reference
 */
static void x_task_ref(codec *x, at_task_ref *t) {
    x_id(x, &t->owner);
    x_id(x, &t->id);
}

/**
 * Encodes or decodes a task.
 * @param x  the codec
 * @param t  the task
 */
static void x_task(codec *x, at_task *t) {
    /* Which task it is, and the image it runs, which it must have. */
    x_id(x, &t->id);
    x_optional_id(x, &t->group);
    x_str(x, &t->image, IMAGE_MAX);
    if (!x->err && (!t->image || !*t->image)) {
        fail(x, AT_ERR_INVALID);
    }

    /* Docker reads zero as "unlimited". */
    x_resources(x, &t->resources);
    if (!x->err && (!t->resources.cpu_milli || t->resources.memory < AT_MIN_MEMORY)) {
        fail(x, AT_ERR_INVALID);
    }

    /* How its container is made, and stopped. */
    X_LIST(x, t, args, nargs, AT_MAX_ARGS, x_string);
    X_LIST(x, t, env, nenv, AT_MAX_ENV, x_string);
    X_LIST(x, t, ports, nports, AT_MAX_PORTS, x_port);
    X_LIST(x, t, mounts, nmounts, AT_MAX_MOUNTS, x_mount);
    x_u32(x, &t->stop_ms);
    if (!x->err && t->stop_ms > AT_MAX_STOP_MS) {
        fail(x, AT_ERR_INVALID);
    }

    /* The health check; its times count only if there is one. */
    X_LIST(x, t, check, ncheck, AT_MAX_ARGS, x_string);
    x_u32(x, &t->check_ms);
    x_u32(x, &t->grace_ms);
    int wrong = t->check_ms < 1000 || t->check_ms > AT_MAX_CHECK_MS || t->grace_ms < 1000 || t->grace_ms > AT_MAX_CHECK_MS;
    if (!x->err && t->ncheck && wrong) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a placement.
 * @param x  the codec
 * @param p  the placement
 */
static void x_placement(codec *x, at_placement *p) {
    x_id(x, &p->node);
    x_task(x, &p->task);
}

/**
 * Encodes or decodes a condition.
 * @param x  the codec
 * @param c  the condition
 */
static void x_condition(codec *x, at_condition *c) {
    x_enum(x, &c->kind, AT_IF_GROUP_ABSENT, AT_IF_GROUP_ABSENT);
    x_id(x, &c->node);
    x_id(x, &c->group);
}

/**
 * Encodes or decodes a hash.
 * @param x     the codec
 * @param hash  the hash
 */
static void x_hash(codec *x, uint8_t hash[AT_HASH]) {
    for (size_t i = 0; i < AT_HASH; i++) {
        hash[i] = (uint8_t)x_num(x, hash[i], 1);
    }
}

/* ---- messages ---- */

static void x_recovery(codec *x, at_recovery *m);
static void x_block_set(codec *x, at_block_set *m);

/**
 * Encodes or decodes HELLO.
 * @param x  the codec
 * @param m  the message
 */
static void x_hello(codec *x, at_hello *m) {
    /* These two come first in every version, so a mismatch is recognizable. */
    uint32_t magic   = MAGIC;
    uint16_t version = m->version ? m->version : AT_PROTOCOL_VERSION;
    x_u32(x, &magic);
    x_u16(x, &version);
    if (!x->err && magic != MAGIC) {
        fail(x, AT_ERR_INVALID);
    }

    /* Only the versions of the protocol that we speak. */
    m->version = version;
    if (!x->err && (version < AT_PROTOCOL_OLDEST || version > AT_PROTOCOL_VERSION)) {
        fail(x, AT_ERR_VERSION);
    }

    /* Who the peer is, and how it means to connect. */
    x_enum(x, &m->role, AT_ROLE_WORKER, AT_ROLE_MASTER);
    x_id(x, &m->id);
    x_u64(x, &m->epoch);
    x_enum(x, &m->standby, 0, 1);

    /* The program it runs. */
    x_optional_id(x, &m->program.release);
    x_optional_id(x, &m->program.platform);
    x_hash(x, m->program.hash);
    x_u64(x, &m->program.made);
    x_u16(x, &m->program.state);

    /* The instance of the cluster that it belongs to, with a statement for
     * each generation. */
    x_u64(x, &m->instance);
    x_u64(x, &m->generation);
    x_u64(x, &m->from);
    X_LIST(x, m, chain, nchain, AT_MAX_CHAIN, x_recovery);

    /* What a worker or an admin adds. */
    x_u32(x, &m->containers);
    x_enum(x, &m->recover, 0, 1);
    x_enum(x, &m->with_blocks, 0, 1);
    x_block_set(x, &m->blocks);

    /* The chain has a statement for each generation, and there are none
     * without an instance. */
    if (!x->err && (m->nchain != m->generation || (!m->instance && m->generation))) {
        fail(x, AT_ERR_INVALID);
    }
}

static void x_bytes(codec *x, const uint8_t **data, uint32_t *len);
static void x_master(codec *x, at_master *m);

/**
 * Encodes or decodes a recovery statement.
 * @param x  the codec
 * @param m  the statement
 */
static void x_recovery(codec *x, at_recovery *m) {
    x_id(x, &m->cluster);
    x_u64(x, &m->generation);
    x_u64(x, &m->instance);
    x_u64(x, &m->previous);
    x_hash(x, m->blocks);
    x_u64(x, &m->made);
    x_bytes(x, &m->signature, &m->signature_len);

    if (!x->err && (!m->generation || !m->instance || !m->previous || m->signature_len > AT_MAX_SIGNATURE)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a chain of statements.
 * @param x  the codec
 * @param m  the chain
 */
static void x_chain(codec *x, at_chain *m) {
    X_LIST(x, m, statements, n, AT_MAX_CHAIN, x_recovery);
}

/**
 * Encodes or decodes WELCOME.
 * @param x  the codec
 * @param m  the message
 */
static void x_welcome(codec *x, at_welcome *m) {
    x_u64(x, &m->epoch);
    x_u16(x, &m->state);
    x_u64(x, &m->instance);
    x_u64(x, &m->generation);
    X_LIST(x, m, chain, nchain, AT_MAX_CHAIN, x_recovery);
    X_LIST(x, m, masters, nmasters, AT_MAX_MASTERS, x_master);
    if (!x->err && (!m->epoch || m->nchain != m->generation)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes REJECT.
 * @param x  the codec
 * @param m  the message
 */
static void x_reject(codec *x, at_reject *m) {
    x_enum(x, &m->code, AT_REJECT_NOT_LEADER, AT_REJECT_REMOVED);
    x_text(x, &m->leader);
    x_text(x, &m->message);
}

/**
 * Encodes or decodes TASK_STATUS.
 * @param x  the codec
 * @param m  the message
 */
static void x_task_status(codec *x, at_task_status *m) {
    x_task_ref(x, &m->task);
    x_enum(x, &m->state, AT_TASK_CLAIMED, AT_TASK_LOST);
    x_i32(x, &m->exit_code);
    x_text(x, &m->message);
    x_enum(x, &m->health, AT_HEALTH_UNCHECKED, AT_HEALTH_BAD);
}

/**
 * Encodes or decodes the address of a node. It may be empty.
 * @param x  the codec
 * @param s  the address
 */
static void x_node_address(codec *x, const char **s) {
    x_str(x, s, AT_ADDR_MAX);
    if (!x->err && *s && (*s)[strspn(*s, "0123456789abcdefABCDEF.:")]) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes NODE_REPORT.
 * @param x  the codec
 * @param m  the message
 */
static void x_node_report(codec *x, at_node_report *m) {
    x_id(x, &m->os);
    x_id(x, &m->arch);
    x_resources(x, &m->total);
    X_LIST(x, m, tasks, ntasks, AT_MAX_REPORTED_TASKS, x_task_status);
    X_LIST(x, m, volumes, nvolumes, AT_MAX_VOLUMES, x_id);
    x_node_address(x, &m->address);
    X_LIST(x, m, attributes, nattributes, AT_MAX_ATTRIBUTES, x_attribute);
}

/**
 * Encodes or decodes TASK_START.
 * @param x  the codec
 * @param m  the message
 */
static void x_task_start(codec *x, at_task_start *m) {
    x_id(x, &m->owner);
    x_task(x, &m->task);
}

/**
 * Encodes or decodes a task with its proof.
 * @param x  the codec
 * @param m  the message
 */
static void x_task_proof(codec *x, at_task_proof *m) {
    x_task_start(x, &m->start);
    x_u64(x, &m->instance);
    x_bytes(x, &m->master.data, &m->master.len);
    x_bytes(x, &m->signature, &m->signature_len);
    if (!x->err && (m->master.len > AT_MAX_CERT || m->signature_len > AT_MAX_SIGNATURE)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes R_ADOPT.
 * @param x  the codec
 * @param m  the message
 */
static void x_adopt(codec *x, at_adopt *m) {
    x_task_start(x, &m->start);
    x_optional_id(x, &m->by);
    x_u64(x, &m->by_made);
}

/**
 * Encodes or decodes what trusting a node would take over.
 * @param x  the codec
 * @param m  the message
 */
static void x_trust_list(codec *x, at_trust_list *m) {
    x_text(x, &m->why);
    X_LIST(x, m, tasks, ntasks, AT_MAX_REPORTED_TASKS, x_task_start);
    x_u32(x, &m->others);
}

/**
 * Encodes or decodes CLAIM.
 * @param x  the codec
 * @param m  the message
 */
static void x_claim(codec *x, at_claim *m) {
    x_u64(x, &m->seq);
    X_LIST(x, m, placements, nplacements, AT_MAX_PLACEMENTS, x_placement);
    X_LIST(x, m, conditions, nconditions, AT_MAX_CONDITIONS, x_condition);
    if (!x->err && !m->nplacements) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes EXECUTE.
 * @param x  the codec
 * @param m  the message
 */
static void x_execute(codec *x, at_execute *m) {
    x_u64(x, &m->seq);
    x_placement(x, &m->placement);
    if (!x->err && !m->seq) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes CLAIM_RESULT.
 * @param x  the codec
 * @param m  the message
 */
static void x_claim_result(codec *x, at_claim_result *m) {
    x_u64(x, &m->seq);
    x_u64(x, &m->revision);
    x_enum(x, &m->code, AT_CLAIM_ACCEPTED, AT_CLAIM_CODES - 1);
    x_u32(x, &m->index);
    x_text(x, &m->message);
}

/**
 * Encodes or decodes a port that is taken.
 * @param x  the codec
 * @param p  the port
 */
static void x_taken_port(codec *x, at_taken_port *p) {
    x_u16(x, &p->port);
    x_enum(x, &p->protocol, AT_TCP, AT_UDP);
    if (!x->err && !p->port) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes NODE.
 * @param x  the codec
 * @param m  the message
 */
static void x_node_info(codec *x, at_node_info *m) {
    x_u64(x, &m->revision);
    x_id(x, &m->id);
    x_enum(x, &m->status, AT_NODE_UP, AT_NODE_UNVERIFIED);
    x_id(x, &m->os);
    x_id(x, &m->arch);

    /* What it has, and what tasks have of it. */
    x_resources(x, &m->total);
    x_resources(x, &m->used);
    X_LIST(x, m, volumes, nvolumes, AT_MAX_VOLUMES, x_id);
    X_LIST(x, m, ports, nports, AT_MAX_TAKEN, x_taken_port);
    x_node_address(x, &m->address);
    X_LIST(x, m, attributes, nattributes, AT_MAX_ATTRIBUTES, x_attribute);
}

/**
 * Encodes or decodes TASK.
 * @param x  the codec
 * @param m  the message
 */
static void x_task_info(codec *x, at_task_info *m) {
    x_u64(x, &m->revision);
    x_task_status(x, &m->status);
    x_optional_id(x, &m->group);
    x_id(x, &m->node);
    x_str(x, &m->image, IMAGE_MAX);
    x_resources(x, &m->resources);
    x_enum(x, &m->stopping, 0, 1);
    X_LIST(x, m, ports, nports, AT_MAX_PORTS, x_port);

    /* Whether a recovery took it over, and with what proof. */
    x_enum(x, &m->doubtful, 0, 1);
    x_enum(x, &m->taken_over, 0, 1);
}

/**
 * Encodes or decodes SYNCED.
 * @param x  the codec
 * @param m  the message
 */
static void x_synced(codec *x, at_synced *m) {
    x_u64(x, &m->revision);
}

/**
 * Encodes or decodes RECOVERY.
 * @param x  the codec
 * @param m  the message
 */
static void x_recovery_state(codec *x, at_recovery_state *m) {
    x_u64(x, &m->generation);
    x_enum(x, &m->recovering, 0, 1);
}

/**
 * Encodes or decodes a saved task.
 * @param x  the codec
 * @param m  the message
 */
static void x_saved_task(codec *x, at_saved_task *m) {
    /* The task, where it runs and how it is doing. */
    x_task_start(x, &m->start);
    x_id(x, &m->node);
    x_enum(x, &m->state, AT_TASK_CLAIMED, AT_TASK_LOST);
    x_i32(x, &m->exit_code);
    x_text(x, &m->message);

    /* The claim it came from, and what has happened to it since. */
    x_u64(x, &m->epoch);
    x_u64(x, &m->seq);
    x_u64(x, &m->ended);
    x_enum(x, &m->stop, 0, 1);
    x_enum(x, &m->unseen, 0, 1);
    x_enum(x, &m->health, AT_HEALTH_UNCHECKED, AT_HEALTH_BAD);

    /* Whether a recovery took it over, and with whose proof. */
    x_optional_id(x, &m->by);
    x_u64(x, &m->by_made);
    x_enum(x, &m->taken_over, 0, 1);
}

/**
 * Encodes or decodes a master.
 * @param x  the codec
 * @param m  the master
 */
static void x_master(codec *x, at_master *m) {
    x_id(x, &m->id);
    x_str(x, &m->addr, AT_ADDR_MAX);
    x_str(x, &m->api, AT_ADDR_MAX);
    x_enum(x, &m->voter, 0, 1);
    x_enum(x, &m->status, AT_MASTER_DOWN, AT_MASTER_LEADER);
}

/**
 * Encodes or decodes a list of masters.
 * @param x  the codec
 * @param m  the message
 */
static void x_master_list(codec *x, at_master_list *m) {
    x_u64(x, &m->cluster);
    X_LIST(x, m, masters, nmasters, AT_MAX_MASTERS, x_master);
}

/**
 * Encodes or decodes JOIN.
 * @param x  the codec
 * @param m  the message
 */
static void x_join(codec *x, at_join *m) {
    x_u64(x, &m->instance);
    x_str(x, &m->addr, AT_ADDR_MAX);
    x_u16(x, &m->port);
    x_str(x, &m->api, AT_ADDR_MAX);
}

/**
 * Encodes or decodes MASTER_API.
 * @param x  the codec
 * @param m  the message
 */
static void x_master_api(codec *x, at_master_api *m) {
    x_str(x, &m->api, AT_ADDR_MAX);
}

/**
 * Encodes or decodes MASTER_RESULT.
 * @param x  the codec
 * @param m  the message
 */
static void x_master_result(codec *x, at_master_result *m) {
    x_enum(x, &m->ok, 0, 1);
    x_text(x, &m->message);
}

/**
 * Encodes or decodes bytes. Decoded ones stay where they are.
 * @param x     the codec
 * @param data  the bytes
 * @param len   how many
 */
static void x_bytes(codec *x, const uint8_t **data, uint32_t *len) {
    x_u32(x, len);
    if (x->err) {
        return;
    }

    /* Then the bytes, which a decoded message points into. */
    if (x->decoding) {
        *data = take(x, *len);
        return;
    }
    uint8_t *p = append(x, *len);
    if (p && *len && *data) {
        memcpy(p, *data, *len);
    }
}

/**
 * Encodes or decodes an entry of Raft's log.
 * @param x  the codec
 * @param e  the entry
 */
static void x_entry(codec *x, at_entry *e) {
    x_u64(x, &e->term);
    x_enum(x, &e->kind, AT_ENTRY_RECORD, AT_ENTRY_MASTERS);
    x_bytes(x, &e->data, &e->len);
}

/**
 * Encodes or decodes RAFT.
 * @param x  the codec
 * @param m  the message
 */
static void x_raft_message(codec *x, at_raft_message *m) {
    x_enum(x, &m->kind, AT_RAFT_ASK, AT_RAFT_SNAPSHOT_REPLY);
    x_id(x, &m->to);
    x_u64(x, &m->cluster);
    x_u64(x, &m->term);

    /* The fields of all kinds, each of which uses some of them. First the
     * places in the log and in a snapshot. */
    x_u64(x, &m->index);
    x_u64(x, &m->log_term);
    x_u64(x, &m->commit);
    x_u64(x, &m->offset);
    x_u64(x, &m->total);

    /* Then the flags, and what it carries: entries, or a snapshot's data. */
    x_enum(x, &m->ok, 0, 1);
    x_enum(x, &m->voter, 0, 1);
    X_LIST(x, m, entries, nentries, AT_MAX_ENTRIES, x_entry);
    x_bytes(x, &m->data, &m->len);
}

/**
 * Encodes or decodes a document.
 * @param x  the codec
 * @param m  the message
 */
static void x_document(codec *x, at_document *m) {
    x_id(x, &m->name);
    x_bytes(x, &m->data, &m->len);
    if (!x->err && m->len > AT_MAX_DOCUMENT) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a request for a task's output.
 * @param x  the codec
 * @param m  the message
 */
static void x_log_request(codec *x, at_log_request *m) {
    x_task_ref(x, &m->task);
    x_u32(x, &m->lines);
    if (!x->err && (!m->lines || m->lines > AT_MAX_LOG_LINES)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a task's output.
 * @param x  the codec
 * @param m  the message
 */
static void x_log_lines(codec *x, at_log_lines *m) {
    x_enum(x, &m->ok, 0, 1);
    x_bytes(x, &m->data, &m->len);
    if (!x->err && m->len > AT_MAX_LOG) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a program.
 * @param x  the codec
 * @param m  the message
 */
static void x_program(codec *x, at_program *m) {
    x_id(x, &m->release);
    x_id(x, &m->platform);
    x_hash(x, m->hash);
    x_u64(x, &m->made);

    /* The versions of what masters save, and of the protocol, that it
     * knows. */
    x_u16(x, &m->state);
    x_u16(x, &m->state_oldest);
    x_u16(x, &m->protocol);
    x_u16(x, &m->oldest);

    x_u32(x, &m->size);
    x_bytes(x, &m->signature, &m->signature_len);
    if (!x->err && m->signature_len > AT_MAX_SIGNATURE) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a piece of a program.
 * @param x  the codec
 * @param m  the message
 */
static void x_piece(codec *x, at_piece *m) {
    x_hash(x, m->hash);
    x_u32(x, &m->offset);
    x_bytes(x, &m->data, &m->len);
    if (!x->err && m->len > AT_MAX_PIECE) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a block of certificates.
 * @param x  the codec
 * @param m  the block
 */
static void x_block(codec *x, at_block *m) {
    x_id(x, &m->cluster);
    x_id(x, &m->id);
    x_enum(x, &m->blocked, 0, 1);
    x_u64(x, &m->until);
    x_u64(x, &m->at);
    x_hash(x, m->admin);
    x_bytes(x, &m->signature, &m->signature_len);

    /* An unblock has no time until which it holds. */
    if (!x->err && (m->signature_len > AT_MAX_SIGNATURE || (!m->blocked && m->until))) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes a certificate.
 * @param x  the codec
 * @param m  the certificate
 */
static void x_cert(codec *x, at_cert *m) {
    x_bytes(x, &m->data, &m->len);
    if (!x->err && (!m->len || m->len > AT_MAX_CERT)) {
        fail(x, AT_ERR_INVALID);
    }
}

/**
 * Encodes or decodes blocks with the certificates of who signed them.
 * @param x  the codec
 * @param m  the message
 */
static void x_block_set(codec *x, at_block_set *m) {
    X_LIST(x, m, blocks, nblocks, AT_MAX_BLOCKS, x_block);
    X_LIST(x, m, certs, ncerts, AT_MAX_BLOCKS, x_cert);
}

/**
 * Encodes or decodes a block as people see it.
 * @param x  the codec
 * @param m  the block
 */
static void x_block_info(codec *x, at_block_info *m) {
    x_id(x, &m->id);
    x_enum(x, &m->blocked, 0, 1);
    x_u64(x, &m->until);
    x_str(x, &m->by, AT_ID_MAX);
    x_u64(x, &m->by_made);
    x_u64(x, &m->at);
}

/**
 * Encodes or decodes a list of blocks.
 * @param x  the codec
 * @param m  the message
 */
static void x_block_list(codec *x, at_block_list *m) {
    X_LIST(x, m, blocks, nblocks, AT_MAX_BLOCKS, x_block_info);
}

/**
 * Encodes or decodes a block as a master keeps it.
 * @param x  the codec
 * @param m  the block
 */
static void x_saved_block(codec *x, at_saved_block *m) {
    x_block_info(x, &m->info);
    x_block(x, &m->block);
    x_u32(x, &m->cert);
}

/**
 * Encodes or decodes a worker that reported to a master that has lost its
 * cluster.
 * @param x  the codec
 * @param m  the worker
 */
static void x_census_worker(codec *x, at_census_worker *m) {
    x_id(x, &m->node);
    x_u64(x, &m->instance);
    x_u64(x, &m->generation);
    x_u32(x, &m->containers);
    x_enum(x, &m->reported, AT_REPORTED_ON_CHAIN, AT_REPORTED_OTHER);
}

/**
 * Encodes or decodes CENSUS.
 * @param x  the codec
 * @param m  the message
 */
static void x_census(codec *x, at_census *m) {
    x_enum(x, &m->state, AT_CENSUS_LOST, AT_CENSUS_RECOVERING);
    x_str(x, &m->leader, AT_ADDR_MAX);
    x_enum(x, &m->journal, 0, 1);
    x_u64(x, &m->instance);
    x_u64(x, &m->generation);

    /* For a recovery: what it would follow or why it cannot, which nodes
     * have reported and which have not, and the blocks it would start from. */
    x_u64(x, &m->follow);
    x_u64(x, &m->follow_generation);
    x_text(x, &m->why);
    X_LIST(x, m, missing, nmissing, AT_MAX_CENSUS, x_id);
    X_LIST(x, m, workers, nworkers, AT_MAX_CENSUS, x_census_worker);
    x_block_set(x, &m->history);
    x_u32(x, &m->records);
}

/**
 * Encodes or decodes RECOVER.
 * @param x  the codec
 * @param m  the message
 */
static void x_recover(codec *x, at_recover *m) {
    x_recovery(x, &m->statement);
    x_block_set(x, &m->history);
}

/**
 * Encodes or decodes what the masters record of a recovery.
 * @param x  the codec
 * @param m  the record
 */
static void x_recovered(codec *x, at_recovered *m) {
    x_chain(x, &m->chain);
    x_block_set(x, &m->history);
}

/**
 * Encodes or decodes a manager in a list.
 * @param x  the codec
 * @param m  the manager
 */
static void x_manager(codec *x, at_manager_info *m) {
    x_id(x, &m->id);
    x_enum(x, &m->connected, 0, 1);
    x_u32(x, &m->ntasks);
    x_resources(x, &m->used);
}

/**
 * Encodes or decodes MANAGER_STATUS.
 * @param x  the codec
 * @param m  the message
 */
static void x_manager_status(codec *x, at_manager_status *m) {
    x_id(x, &m->id);
    x_enum(x, &m->status, AT_MANAGER_AWAY, AT_MANAGER_REMOVED);
}

/**
 * Encodes or decodes a list of managers.
 * @param x  the codec
 * @param m  the message
 */
static void x_manager_list(codec *x, at_manager_list *m) {
    X_LIST(x, m, managers, nmanagers, AT_MAX_MANAGERS, x_manager);
}

/**
 * Encodes or decodes how a server is doing.
 * @param x  the codec
 * @param m  the server
 */
static void x_server(codec *x, at_server_info *m) {
    x_enum(x, &m->role, AT_ROLE_WORKER, AT_ROLE_MASTER);
    x_id(x, &m->id);
    x_optional_id(x, &m->process);
    x_str(x, &m->address, AT_ADDR_MAX);
    x_optional_id(x, &m->release);
    x_optional_id(x, &m->platform);
    x_enum(x, &m->state, AT_SERVER_DONE, AT_SERVER_OTHER);
}

/**
 * Encodes or decodes a list of servers.
 * @param x  the codec
 * @param m  the message
 */
static void x_server_list(codec *x, at_server_list *m) {
    x_text(x, &m->stopped);
    X_LIST(x, m, servers, nservers, AT_MAX_SERVERS, x_server);
}

/**
 * Checks whether text can be the name of a registry: the first part of an
 * image's name, as Docker sees it.
 * @param name  the text
 * @return      nonzero if it can
 */
int at_registry_valid(const char *name) {
    size_t n = strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789.-:[]");
    if (name[n] || n > AT_REGISTRY_MAX) {
        return 0;
    }
    return strpbrk(name, ".:") != NULL || strcmp(name, "localhost") == 0;
}

/**
 * Encodes or decodes a login for a registry.
 * @param x  the codec
 * @param m  the login
 */
static void x_login(codec *x, at_login *m) {
    x_str(x, &m->registry, AT_REGISTRY_MAX);
    x_text(x, &m->username);
    x_str(x, &m->password, AT_LOGIN_MAX);
    x_enum(x, &m->kind, AT_LOGIN_PASSWORD, AT_LOGIN_AWS);
    if (!x->err && !at_registry_valid(m->registry)) {
        fail(x, AT_ERR_INVALID);
    }
}

/* Defines at_encode_name and at_decode_name, both in terms of x_name. Both
 * return AT_OK or an error. */
#define DEFINE_MESSAGE(name)                                                        \
    int at_encode_##name(at_buf *out, const at_##name *m) {                         \
        at_##name copy = *m;                                                        \
        codec     x    = { 0 };                                                     \
        x.out          = out;                                                       \
        out->len       = 0;                                                         \
        x_##name(&x, &copy);                                                        \
        return x.err;                                                               \
    }                                                                               \
    int at_decode_##name(at_arena *a, const void *data, size_t len, at_##name *m) { \
        codec x    = { 0 };                                                         \
        x.decoding = 1;                                                             \
        x.in       = data;                                                          \
        x.left     = len;                                                           \
        x.arena    = a;                                                             \
        memset(m, 0, sizeof *m);                                                    \
        x_##name(&x, m);                                                            \
        if (x.left) {                                                               \
            fail(&x, AT_ERR_INVALID);                                               \
        }                                                                           \
        return x.err;                                                               \
    }

DEFINE_MESSAGE(hello)
DEFINE_MESSAGE(welcome)
DEFINE_MESSAGE(reject)
DEFINE_MESSAGE(node_report)
DEFINE_MESSAGE(task_start)
DEFINE_MESSAGE(task_ref)
DEFINE_MESSAGE(task_status)
DEFINE_MESSAGE(claim)
DEFINE_MESSAGE(claim_result)
DEFINE_MESSAGE(execute)
DEFINE_MESSAGE(node_info)
DEFINE_MESSAGE(task_info)
DEFINE_MESSAGE(synced)
DEFINE_MESSAGE(recovery_state)
DEFINE_MESSAGE(saved_task)
DEFINE_MESSAGE(master_list)
DEFINE_MESSAGE(join)
DEFINE_MESSAGE(master_api)
DEFINE_MESSAGE(master_result)
DEFINE_MESSAGE(raft_message)
DEFINE_MESSAGE(document)
DEFINE_MESSAGE(log_request)
DEFINE_MESSAGE(log_lines)
DEFINE_MESSAGE(program)
DEFINE_MESSAGE(recovery)
DEFINE_MESSAGE(chain)
DEFINE_MESSAGE(census)
DEFINE_MESSAGE(recover)
DEFINE_MESSAGE(recovered)
DEFINE_MESSAGE(piece)
DEFINE_MESSAGE(server_list)
DEFINE_MESSAGE(manager_list)
DEFINE_MESSAGE(manager_status)
DEFINE_MESSAGE(block)
DEFINE_MESSAGE(block_set)
DEFINE_MESSAGE(block_list)
DEFINE_MESSAGE(saved_block)
DEFINE_MESSAGE(login)
DEFINE_MESSAGE(task_proof)
DEFINE_MESSAGE(adopt)
DEFINE_MESSAGE(trust_list)
