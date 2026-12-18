#include "net/instance.h"

#include "core/util.h"
#include "net/program.h"
#include "net/tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* So that nothing else the CA signs, such as a program, can pass for this. */
#define PURPOSE  "atlas recovery 1\n"
#define FILE_MAX (1024u * 1024u)

/* ---- statements ---- */

/**
 * Computes what is signed of a statement: all of it but the signature.
 * @param r     the statement
 * @param hash  set to the hash
 * @return      nonzero on success
 */
int at_recovery_hash(const at_recovery *r, uint8_t hash[AT_HASH]) {
    at_buf      b       = { 0 };
    at_recovery plain   = *r;
    plain.signature     = NULL;
    plain.signature_len = 0;

    int ok = at_encode_recovery(&b, &plain) == AT_OK && at_ca_hash(PURPOSE, &b, hash);
    at_buf_free(&b);
    return ok;
}

/**
 * Signs a statement with the CA's key.
 * @param r          the statement; its signature is set
 * @param ca_dir     the CA's directory
 * @param signature  room for the signature, which must stay
 * @return           nonzero on success
 */
int at_recovery_sign(at_recovery *r, const char *ca_dir, uint8_t signature[AT_MAX_SIGNATURE]) {
    uint8_t hash[AT_HASH];
    size_t  len = 0;
    int     ok  = at_recovery_hash(r, hash) && at_ca_sign(ca_dir, hash, signature, &len);

    r->signature     = signature;
    r->signature_len = (uint32_t)len;
    return ok;
}

/**
 * Checks whether our CA signed a statement.
 * @param tls  our certificates, or NULL if we have none
 * @param r    the statement
 * @return     nonzero if it did
 */
static int signed_by_ca(at_tls *tls, const at_recovery *r) {
    uint8_t hash[AT_HASH];
    return tls && r->signature_len && at_recovery_hash(r, hash) && at_tls_signed(tls, hash, r->signature, r->signature_len);
}

/**
 * Checks whether two statements are the same, signature and all.
 * @param a  one
 * @param b  the other
 * @return   nonzero if they are
 */
int at_recovery_same(const at_recovery *a, const at_recovery *b) {
    at_buf x = { 0 }, y = { 0 };
    int    same = at_encode_recovery(&x, a) == AT_OK && at_encode_recovery(&y, b) == AT_OK && x.len == y.len && memcmp(x.data, y.data, x.len) == 0;
    at_buf_free(&x);
    at_buf_free(&y);
    return same;
}

/* ---- deciding about a master ---- */

/**
 * Checks the chain of an instance: one statement for each generation, each
 * following the one before, signed by our CA, of our cluster, ending in the
 * instance.
 * @param tls         our certificates, or NULL
 * @param cluster     our cluster's name
 * @param instance    the instance
 * @param generation  how many recoveries it has had
 * @param chain       its statements
 * @param n           how many
 * @return            nonzero if it is valid
 */
int at_chain_valid(at_tls *tls, const char *cluster, uint64_t instance, uint64_t generation, const at_recovery *chain, uint32_t n) {
    if (n != generation || !instance) {
        return 0;
    }
    for (uint32_t i = 0; i < n; i++) {
        const at_recovery *r     = &chain[i];
        int                links = i == 0 || r->previous == chain[i - 1].instance;
        if (r->generation != i + 1 || strcmp(r->cluster, cluster) != 0 || !links || !signed_by_ca(tls, r)) {
            return 0;
        }
    }
    return !n || chain[n - 1].instance == instance;
}

/**
 * Checks a master's own chain.
 * @param tls      our certificates, or NULL
 * @param cluster  our cluster's name
 * @param w        what the master said
 * @return         nonzero if it is valid
 */
static int valid_chain(at_tls *tls, const char *cluster, const at_welcome *w) {
    return at_chain_valid(tls, cluster, w->instance, w->generation, w->chain, w->nchain);
}

/**
 * Checks whether a master's chain starts with ours, statement for statement.
 * @param have  what we have
 * @param w     what the master said, with a valid chain at least as long
 * @return      nonzero if it does
 */
static int same_history(const at_instance *have, const at_welcome *w) {
    for (uint32_t i = 0; i < have->nchain; i++) {
        if (!at_recovery_same(&have->chain[i], &w->chain[i])) {
            return 0;
        }
    }
    return 1;
}

/**
 * Checks whether a master's chain leads from our instance to its own: its
 * statement of the next generation follows ours, and up to there it is ours.
 * @param have  what we have
 * @param w     what the master said, with a valid chain
 * @return      nonzero if it does
 */
static int follows(const at_instance *have, const at_welcome *w) {
    return w->generation > have->generation && w->chain[have->generation].previous == have->instance && same_history(have, w);
}

/**
 * Decides whether a master may lead us.
 * @param tls      our certificates, or NULL if we have none; then no recovery counts
 * @param cluster  our cluster's name
 * @param have     the instance we belong to
 * @param w        what the master said
 * @param why      set to the reason, if it is refused
 * @param size     room in why
 * @return         an at_instance_answer
 */
int at_instance_check(at_tls *tls, const char *cluster, const at_instance *have, const at_welcome *w, char *why, size_t size) {
    unsigned long long ours = have->instance, its = w->instance;
    if (!its && !ours) {
        return AT_INSTANCE_SAME;
    }
    if (!its) {
        snprintf(why, size, "it keeps no instance of the cluster, and we belong to %016llx", ours);
        return AT_INSTANCE_REFUSED;
    }

    /* Its chain must hold before anything else counts; with it, an instance
     * we do not have yet is one to join. */
    if (!valid_chain(tls, cluster, w)) {
        snprintf(why, size, "the recoveries of its instance %016llx are not signed by our CA, or do not follow each other", its);
        return AT_INSTANCE_REFUSED;
    }
    if (!ours) {
        return AT_INSTANCE_NEW;
    }

    if (ours == its && have->generation == w->generation && same_history(have, w)) {
        return AT_INSTANCE_SAME;
    }
    if (ours == its) {
        snprintf(why, size, "it tells another history of our instance %016llx", ours);
        return AT_INSTANCE_REFUSED;
    }

    /* Another instance counts only if it was recovered from ours. */
    if (follows(have, w)) {
        return AT_INSTANCE_NEW;
    }
    snprintf(why, size, "it leads instance %016llx, and we belong to %016llx, which that does not follow", its, ours);
    return AT_INSTANCE_REFUSED;
}

/**
 * Replaces the chain we keep by a copy of another.
 * @param in     what we keep
 * @param chain  the statements
 * @param n      how many
 * @return       nonzero on success
 */
static int copy_chain(at_instance *in, const at_recovery *chain, uint32_t n) {
    /* Encoding and decoding them makes a copy: the names in the new arena,
     * the signatures in the encoded bytes. */
    at_welcome all   = { 1, 0, in->instance, n, (at_recovery *)(uintptr_t)chain, n, NULL, 0 };
    at_arena   arena = { 0 };
    at_buf     b     = { 0 };
    int        ok    = at_encode_welcome(&b, &all) == AT_OK && at_decode_welcome(&arena, b.data, b.len, &all) == AT_OK;
    if (!ok) {
        at_buf_free(&b);
        at_arena_free(&arena);
        return 0;
    }

    at_arena_free(&in->arena);
    at_buf_free(&in->encoded);
    in->arena   = arena;
    in->encoded = b;
    in->chain   = all.chain;
    in->nchain  = all.nchain;
    return 1;
}

/**
 * Checks whether one instance lies on the chain of another: it is that one, or
 * one that it follows from. Both chains must be valid.
 * @param a  the one
 * @param b  the other
 * @return   nonzero if it does
 */
int at_instance_on_chain(const at_instance *a, const at_instance *b) {
    if (a->generation > b->generation) {
        return 0;
    }
    for (uint32_t i = 0; i < a->nchain; i++) {
        if (!at_recovery_same(&a->chain[i], &b->chain[i])) {
            return 0;
        }
    }
    return a->generation == b->generation ? a->instance == b->instance : b->chain[a->generation].previous == a->instance;
}

/**
 * Sets what we keep to an instance and its chain, which is copied.
 * @param in          what we keep
 * @param instance    the instance
 * @param generation  how many recoveries it has had
 * @param from        the one it came from, or 0
 * @param chain       its statements, one for each generation
 */
void at_instance_set(at_instance *in, uint64_t instance, uint64_t generation, uint64_t from, const at_recovery *chain) {
    in->instance   = instance;
    in->generation = generation;
    in->from       = from;
    if (!copy_chain(in, chain, (uint32_t)generation)) {
        at_die("cannot copy the chain of instance %016llx", (unsigned long long)instance);
    }
}

/**
 * Joins the instance that a master leads, after at_instance_check said so.
 * The one we had becomes where we came from, unless we already came from one.
 * @param have  what we keep, which is changed
 * @param w     what the master said
 */
void at_instance_take(at_instance *have, const at_welcome *w) {
    if (have->instance && have->instance != w->instance && !have->from) {
        have->from = have->instance;
    }
    have->instance   = w->instance;
    have->generation = w->generation;
    if (!copy_chain(have, w->chain, w->nchain)) {
        at_die("cannot copy the chain of instance %016llx", (unsigned long long)w->instance);
    }
}

/**
 * Replaces the blocks that we keep by those that a master sent.
 * @param in    what we keep
 * @param data  an encoded at_block_set
 * @param len   its length
 * @return      nonzero if they are valid and changed anything
 */
int at_instance_set_blocks(at_instance *in, const uint8_t *data, size_t len) {
    at_arena     arena = { 0 };
    at_block_set m;
    int          ok = len <= AT_MAX_BLOCK_SET && at_decode_block_set(&arena, data, len, &m) == AT_OK;
    at_arena_free(&arena);
    if (!ok || (len == in->blocks.len && (!len || memcmp(data, in->blocks.data, len) == 0))) {
        return 0;
    }

    in->blocks.len = 0;
    at_buf_add(&in->blocks, data, len);
    return 1;
}

/**
 * Replaces the masters that we know by the cluster's list. Addresses that are
 * too long for one are left out.
 * @param in    what we keep
 * @param list  the masters
 * @param n     how many
 * @return      nonzero if that changed anything
 */
int at_instance_set_masters(at_instance *in, const at_master *list, uint32_t n) {
    char     (*now)[AT_ADDR_MAX + 1] = at_xcalloc(n + 1, sizeof *now);
    uint32_t count                   = 0;
    for (uint32_t i = 0; i < n && i < AT_MAX_MASTERS; i++) {
        if (!list[i].addr || strlen(list[i].addr) > AT_ADDR_MAX) {
            continue;
        }
        strcpy(now[count++], list[i].addr);
    }

    int changed = count != in->nmasters || (count && memcmp(now, in->masters, count * sizeof *now) != 0);
    free(in->masters);
    in->masters  = now;
    in->nmasters = count;
    return changed;
}

/* ---- the file ---- */

/**
 * Reads a number written as 16 hexadecimal digits.
 * @param v    the JSON value, or NULL
 * @param out  set to the number, or 0 if there is none
 * @return     nonzero if it is valid
 */
static int read_number(yyjson_val *v, uint64_t *out) {
    const char *s = yyjson_get_str(v);
    uint8_t     bytes[8];
    *out = 0;
    if (!v) {
        return 1;
    }
    if (!s || !at_from_hex(bytes, sizeof bytes, s)) {
        return 0;
    }

    for (size_t i = 0; i < sizeof bytes; i++) {
        *out = *out << 8 | bytes[i];
    }
    return 1;
}

/**
 * Reads the chain, one statement as hexadecimal digits for each generation.
 * @param in    what we keep; its chain is set
 * @param list  the JSON array, or NULL
 * @return      nonzero if it is valid
 */
static int read_chain(at_instance *in, yyjson_val *list) {
    size_t       n     = yyjson_arr_size(list);
    at_recovery *chain = at_xcalloc(n + 1, sizeof *chain);
    uint8_t    **bytes = at_xcalloc(n + 1, sizeof *bytes); /* which the signatures point into */
    at_arena     arena = { 0 };
    int          ok    = n == in->generation && n <= AT_MAX_CHAIN && (list ? yyjson_is_arr(list) : !n);

    /* Decodes each statement into a temporary arena; copy_chain then makes
     * the copy that we keep. */
    if (ok && list) {
        size_t      i, max;
        yyjson_val *v;
        yyjson_arr_foreach(list, i, max, v) {
            const char *hex = yyjson_get_str(v);
            size_t      len = hex ? strlen(hex) / 2 : 0;
            bytes[i]        = at_xcalloc(len + 1, 1);
            ok              = ok && hex && at_from_hex(bytes[i], len, hex) && at_decode_recovery(&arena, bytes[i], len, &chain[i]) == AT_OK;
        }
    }

    ok = ok && copy_chain(in, chain, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        free(bytes[i]);
    }
    free(bytes);
    at_arena_free(&arena);
    free(chain);
    return ok;
}

/**
 * Reads the masters' addresses.
 * @param in    what we keep; its masters are set
 * @param list  the JSON array, or NULL
 * @return      nonzero if it is valid
 */
static int read_masters(at_instance *in, yyjson_val *list) {
    at_master   all[AT_MAX_MASTERS];
    uint32_t    n = 0;
    size_t      i, max;
    yyjson_val *v;
    if (list && (!yyjson_is_arr(list) || yyjson_arr_size(list) > AT_MAX_MASTERS)) {
        return 0;
    }

    yyjson_arr_foreach(list, i, max, v) {
        all[n].addr = yyjson_get_str(v);
        if (!all[n++].addr) {
            return 0;
        }
    }
    at_instance_set_masters(in, all, n);
    return 1;
}

/**
 * Reads the one master that a master asks to join again.
 * @param in  what we keep; its master is set
 * @param v   the JSON string, or NULL
 * @return    nonzero if it is valid
 */
static int read_master(at_instance *in, yyjson_val *v) {
    const char *addr = yyjson_get_str(v);
    if (!v) {
        return 1;
    }
    if (!addr || !*addr || strlen(addr) > AT_ADDR_MAX) {
        return 0;
    }
    snprintf(in->master, sizeof in->master, "%s", addr);
    return 1;
}

/**
 * Reads the blocks that we keep.
 * @param in    what we keep; its blocks are set
 * @param v     the JSON string, or NULL
 * @return      nonzero if they are valid
 */
static int read_blocks(at_instance *in, yyjson_val *v) {
    const char *hex = yyjson_get_str(v);
    if (!v) {
        return 1;
    }

    /* at_instance_set_blocks also says no when they are those we keep
     * already. */
    size_t   len  = hex ? strlen(hex) / 2 : 0;
    uint8_t *data = at_xcalloc(len + 1, 1);
    int      ok   = hex && at_from_hex(data, len, hex);
    ok            = ok && (at_instance_set_blocks(in, data, len) || in->blocks.len == len);
    free(data);
    return ok;
}

/**
 * Reads the instance we belong to. A file that is not there is no instance.
 * @param in    set to what we keep; free it with at_instance_free
 * @param path  the file
 * @param why   set to what is wrong, if it is not valid
 * @param size  room in why
 * @return      nonzero if it is valid
 */
int at_instance_load(at_instance *in, const char *path, char *why, size_t size) {
    size_t len  = 0;
    char  *text = at_read_file(path, FILE_MAX, &len);
    memset(in, 0, sizeof *in);
    if (!text) {
        return 1;
    }

    yyjson_doc *doc  = yyjson_read(text, len, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *gen  = yyjson_obj_get(root, "generation");
    in->generation   = yyjson_get_uint(gen);
    int ok           = yyjson_is_obj(root) && (!gen || yyjson_is_uint(gen));

    /* Every part must be valid; the chain is read after the generation,
     * which says how long it must be. */
    ok = ok && read_number(yyjson_obj_get(root, "instance"), &in->instance) && read_number(yyjson_obj_get(root, "from"), &in->from);
    ok = ok && (in->instance || !in->generation) && read_chain(in, yyjson_obj_get(root, "chain"));
    ok = ok && read_masters(in, yyjson_obj_get(root, "masters")) && read_master(in, yyjson_obj_get(root, "master"));
    ok = ok && read_blocks(in, yyjson_obj_get(root, "blocks"));
    yyjson_doc_free(doc);
    free(text);

    if (!ok) {
        snprintf(why, size, "%s is not valid; it was written by Atlas, and should not have been changed", path);
        at_instance_free(in);
    }
    return ok;
}

/**
 * Adds a number as 16 hexadecimal digits, unless it is 0.
 * @param doc  the JSON document
 * @param obj  the object
 * @param key  the key
 * @param v    the number
 */
static void add_number(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, uint64_t v) {
    if (!v) {
        return;
    }

    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)v);
    yyjson_mut_obj_add_strcpy(doc, obj, key, text);
}

/**
 * Writes the instance we belong to, and waits until it is on disk.
 * @param in    what we keep
 * @param path  the file
 * @return      nonzero on success
 */
int at_instance_save(const at_instance *in, const char *path) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    add_number(doc, root, "instance", in->instance);
    yyjson_mut_obj_add_uint(doc, root, "generation", in->generation);
    add_number(doc, root, "from", in->from);

    /* A master keeps one master to ask; the other parts, all of them. */
    if (in->master[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "master", in->master);
    }
    yyjson_mut_val *masters = in->nmasters ? yyjson_mut_obj_add_arr(doc, root, "masters") : NULL;
    for (uint32_t i = 0; i < in->nmasters; i++) {
        yyjson_mut_arr_add_strcpy(doc, masters, in->masters[i]);
    }

    if (in->blocks.len) {
        char *hex = at_xcalloc(2 * in->blocks.len + 1, 1);
        at_to_hex(hex, in->blocks.data, in->blocks.len);
        yyjson_mut_obj_add_strcpy(doc, root, "blocks", hex);
        free(hex);
    }

    yyjson_mut_val *chain = yyjson_mut_obj_add_arr(doc, root, "chain");
    for (uint32_t i = 0; i < in->nchain; i++) {
        at_buf b   = { 0 };
        char  *hex = NULL;

        if (at_encode_recovery(&b, &in->chain[i]) == AT_OK) {
            hex = at_xcalloc(2 * b.len + 1, 1);
            at_to_hex(hex, b.data, b.len);
            yyjson_mut_arr_add_strcpy(doc, chain, hex);
        }
        free(hex);
        at_buf_free(&b);
    }

    return at_save_json(doc, path);
}

/**
 * Frees what at_instance_load or at_instance_take made.
 * @param in  what we keep
 */
void at_instance_free(at_instance *in) {
    at_arena_free(&in->arena);
    at_buf_free(&in->encoded);
    at_buf_free(&in->blocks);
    free(in->masters);
    memset(in, 0, sizeof *in);
}

/**
 * Forgets which instance of the cluster we belong to, so that we can join
 * another. The blocks stay: they are signed, so they count wherever the CA
 * is the same (docs/recovery.md).
 * @param path  the file
 * @param why   set to what went wrong
 * @param size  room in why
 * @return      nonzero on success
 */
int at_instance_leave(const char *path, char *why, size_t size) {
    at_instance in;
    if (!at_instance_load(&in, path, why, size)) {
        return 0;
    }

    /* Everything else goes. */
    at_buf blocks = in.blocks;
    in.blocks     = (at_buf){ 0 };
    at_instance_free(&in);
    in.blocks = blocks;

    int ok = at_instance_save(&in, path);
    at_buf_free(&in.blocks);
    if (!ok) {
        snprintf(why, size, "cannot write %s", path);
    }
    return ok;
}
