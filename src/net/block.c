#include "net/block.h"

#include "core/util.h"
#include "net/program.h"

#include <mbedtls/x509_crt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* So that nothing else an admin's key signs can pass for a block. */
#define PURPOSE "atlas block 1\n"

/* A block that was found valid, while the history is put together. */
typedef struct {
    const at_block *block;
    const at_cert  *cert;
    uint8_t         hash[AT_HASH]; /* of the whole record, signature and all */
    at_signer       who;
} candidate;

/* ---- one block ---- */

/**
 * Computes the hash of a certificate, by which a block names it.
 * @param c     the certificate
 * @param hash  set to the hash
 * @return      nonzero on success
 */
int at_cert_hash(const at_cert *c, uint8_t hash[AT_HASH]) {
    at_buf b = { 0 };
    at_buf_add(&b, c->data, c->len);
    int ok = at_ca_hash("", &b, hash);
    at_buf_free(&b);
    return ok;
}

/**
 * Reads our own certificate, cert.pem, as DER.
 * @param dir  the directory with it
 * @param out  set to the certificate
 * @return     nonzero on success
 */
int at_cert_read(const char *dir, at_buf *out) {
    char             path[1024];
    mbedtls_x509_crt cert;
    mbedtls_x509_crt_init(&cert);
    snprintf(path, sizeof path, "%s/cert.pem", dir);

    int ok = mbedtls_x509_crt_parse_file(&cert, path) == 0;
    if (ok) {
        out->len = 0;
        at_buf_add(out, cert.raw.p, cert.raw.len);
    }
    mbedtls_x509_crt_free(&cert);
    return ok;
}

/**
 * Computes what an admin signs of a block: all of it but the signature.
 * @param b     the block
 * @param hash  set to the hash
 * @return      nonzero on success
 */
int at_block_hash(const at_block *b, uint8_t hash[AT_HASH]) {
    at_buf   e          = { 0 };
    at_block plain      = *b;
    plain.signature     = NULL;
    plain.signature_len = 0;

    int ok = at_encode_block(&e, &plain) == AT_OK && at_ca_hash(PURPOSE, &e, hash);
    at_buf_free(&e);
    return ok;
}

/**
 * Signs a block with our own key, as the admin whose certificate it is.
 * @param b          the block; its admin and signature are set
 * @param cert       our certificate
 * @param dir        the directory with our key, key.pem
 * @param signature  room for the signature, which must stay
 * @return           nonzero on success
 */
int at_block_sign(at_block *b, const at_cert *cert, const char *dir, uint8_t signature[AT_MAX_SIGNATURE]) {
    char    path[1024];
    uint8_t hash[AT_HASH];
    size_t  len = 0;
    snprintf(path, sizeof path, "%s/key.pem", dir);

    int ok           = at_cert_hash(cert, b->admin) && at_block_hash(b, hash) && at_key_sign(path, hash, signature, &len);
    b->signature     = signature;
    b->signature_len = (uint32_t)len;
    return ok;
}

/**
 * Finds the certificate of the admin who signed a block.
 * @param s  the blocks with their certificates
 * @param b  one of the blocks
 * @return   the certificate, or NULL if it is not there
 */
const at_cert *at_block_cert(const at_block_set *s, const at_block *b) {
    uint8_t hash[AT_HASH];
    for (uint32_t i = 0; i < s->ncerts; i++) {
        if (at_cert_hash(&s->certs[i], hash) && memcmp(hash, b->admin, AT_HASH) == 0) {
            return &s->certs[i];
        }
    }
    return NULL;
}

/**
 * Checks who signed a block: an admin whose certificate our CA made, and whose
 * key made the signature, of our cluster. When that admin may have done so is
 * for the caller to decide.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param b        the block
 * @param cert     the certificate that it names, or NULL
 * @param who      set to what the certificate says
 * @return         nonzero if it is valid
 */
int at_block_check(at_tls *tls, const char *cluster, const at_block *b, const at_cert *cert, at_signer *who) {
    uint8_t hash[AT_HASH];
    if (!tls || !cert || strcmp(b->cluster, cluster) != 0 || !at_cert_hash(cert, hash) || memcmp(hash, b->admin, AT_HASH) != 0) {
        return 0;
    }
    return at_block_hash(b, hash) && at_tls_check_signer(tls, cert->data, cert->len, hash, b->signature, b->signature_len, who) && strcmp(who->role, "admin") == 0;
}

/* ---- sets ---- */

/**
 * Checks whether a block history blocks a certificate: the last block for its
 * ID ends at or after the time it was made.
 * @param s     the history, for each ID the last block
 * @param id    the certificate's ID
 * @param made  when it was made
 * @return      nonzero if it is blocked
 */
int at_block_set_blocks(const at_block_set *s, const char *id, uint64_t made) {
    const at_block *last = NULL;
    for (uint32_t i = 0; i < s->nblocks; i++) {
        if (strcmp(s->blocks[i].id, id) != 0) {
            continue;
        }
        last = &s->blocks[i];
    }
    return last && last->blocked && last->until >= made;
}

/**
 * Computes the hash of a block history, which a recovery statement has.
 * @param s     the history
 * @param hash  set to the hash
 * @return      nonzero on success
 */
int at_block_set_hash(const at_block_set *s, uint8_t hash[AT_HASH]) {
    at_buf b  = { 0 };
    int    ok = at_encode_block_set(&b, s) == AT_OK && at_ca_hash("atlas blocks 1\n", &b, hash);
    at_buf_free(&b);
    return ok;
}

/**
 * Tells whether blocks are few enough for workers to keep, and to send in a
 * HELLO.
 * @param s  the blocks
 * @return   nonzero if they are
 */
int at_block_set_fits(const at_block_set *s) {
    at_buf b  = { 0 };
    int    ok = at_encode_block_set(&b, s) == AT_OK && b.len <= AT_MAX_BLOCK_SET;
    at_buf_free(&b);
    return ok;
}

/**
 * Frees the lists of a set that at_block_history made; not what they point to.
 * @param s  the set
 */
void at_block_set_free(at_block_set *s) {
    free(s->blocks);
    free(s->certs);
    memset(s, 0, sizeof *s);
}

/* ---- the history of a recovery ---- */

/**
 * Decides whether the admin who signed a block may have done so then. A block
 * only shuts out more, so it counts also from a certificate that has expired
 * since; an unblock only if the certificate is still valid, as nothing shows
 * when a signature was made. Neither may be from the future, or block what is
 * made long after it.
 * @param b    the block
 * @param who  who signed it
 * @param now  the time now
 * @return     nonzero if it may
 */
int at_block_in_time(const at_block *b, const at_signer *who, uint64_t now) {
    int started = b->at + AT_CERT_EARLY >= who->made && b->at <= who->expires;
    int sane    = b->at <= now + AT_CLOCK_MAX && (!b->blocked || b->until <= b->at + AT_CLOCK_MAX);
    return started && sane && (b->blocked || who->expires >= now);
}

/**
 * Tells whether a block was found already, by the hash of the whole record.
 * @param all   what was found
 * @param n     how many
 * @param hash  the hash
 * @return      nonzero if it was
 */
static int found(const candidate *all, size_t n, const uint8_t hash[AT_HASH]) {
    for (size_t i = 0; i < n; i++) {
        if (memcmp(all[i].hash, hash, AT_HASH) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Collects the valid blocks of all sets, each once.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param sets     the sets
 * @param n        how many
 * @param now      the time now
 * @param count    set to how many were found
 * @return         them, to be freed
 */
static candidate *collect(at_tls *tls, const char *cluster, const at_block_set *sets, size_t n, uint64_t now, size_t *count) {
    size_t total = 0;
    for (size_t i = 0; i < n; i++) {
        total += sets[i].nblocks;
    }
    candidate *all = at_xcalloc(total + 1, sizeof *all);

    *count = 0;
    for (size_t i = 0; i < n; i++) {
        for (uint32_t k = 0; k < sets[i].nblocks; k++) {
            candidate *c = &all[*count];
            at_buf     e = { 0 };
            c->block     = &sets[i].blocks[k];
            c->cert      = at_block_cert(&sets[i], c->block);

            /* A block counts once, if it is valid and of its time; one that
             * does not count is overwritten by the next. */
            int ok = at_encode_block(&e, c->block) == AT_OK && at_ca_hash("", &e, c->hash);
            ok     = ok && !found(all, *count, c->hash) && at_block_check(tls, cluster, c->block, c->cert, &c->who) && at_block_in_time(c->block, &c->who, now);
            *count += ok ? 1 : 0;
            at_buf_free(&e);
        }
    }
    return all;
}

/**
 * Orders blocks by when they were made, and by their hash where that is the
 * same, so that the order does not depend on who brought them.
 * @param a  one candidate
 * @param b  another
 * @return   less than, equal to or greater than 0
 */
static int by_time(const void *a, const void *b) {
    const candidate *x = a, *y = b;
    if (x->block->at != y->block->at) {
        return x->block->at < y->block->at ? -1 : 1;
    }
    return memcmp(x->hash, y->hash, AT_HASH);
}

/**
 * Finds the last block that counted for an ID.
 * @param last  the last that counted, for each ID so far
 * @param n     how many
 * @param id    the ID
 * @return      its place in last, or n if there is none
 */
static size_t last_for(const candidate *const *last, size_t n, const char *id) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(last[i]->block->id, id) == 0) {
            return i;
        }
    }
    return n;
}

/**
 * Goes through the blocks in order, and keeps for each ID the last that
 * counted. One counts unless the admin who signed it was blocked then.
 * @param all    the blocks, in order
 * @param n      how many
 * @param count  set to how many IDs there are
 * @return       for each ID its last block, to be freed
 */
static const candidate **decide(const candidate *all, size_t n, size_t *count) {
    const candidate **last = at_xcalloc(n + 1, sizeof *last);
    *count                 = 0;
    for (size_t i = 0; i < n; i++) {
        const candidate *c     = &all[i];
        size_t           admin = last_for(last, *count, c->who.id);
        if (admin < *count && last[admin]->block->blocked && last[admin]->block->until >= c->who.made) {
            continue;
        }

        size_t at = last_for(last, *count, c->block->id);
        last[at]  = c;
        *count += at == *count;
    }
    return last;
}

/**
 * Adds a block, and its certificate unless the set has it already.
 * @param out  the set
 * @param c    the block
 */
static void add_to(at_block_set *out, const candidate *c) {
    out->blocks[out->nblocks++] = *c->block;
    for (uint32_t i = 0; i < out->ncerts; i++) {
        if (out->certs[i].data == c->cert->data) {
            return;
        }
    }
    out->certs[out->ncerts++] = *c->cert;
}

/**
 * Puts together the block history of a recovery, from the blocks that workers
 * and a journal brought, in the same way whoever brought which: for each ID
 * the last block that counts, in the order in which they were made. What is
 * not valid is left out. See docs/recovery.md.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param sets     what was brought
 * @param n        how many sets
 * @param now      the time now, in seconds since 1970
 * @param out      set to the history, which points into the sets; free it
 *                 with at_block_set_free
 * @param records  set to how many valid blocks there were, each once
 * @return         nonzero if it is small enough to keep
 */
int at_block_history(at_tls *tls, const char *cluster, const at_block_set *sets, size_t n, uint64_t now, at_block_set *out, uint32_t *records) {
    size_t     count = 0, nlast = 0;
    candidate *all = collect(tls, cluster, sets, n, now, &count);
    qsort(all, count, sizeof *all, by_time);
    const candidate **last = decide(all, count, &nlast);

    /* In the order in which they were made, as the masters applied them. */
    memset(out, 0, sizeof *out);
    out->blocks = at_xcalloc(nlast + 1, sizeof *out->blocks);
    out->certs  = at_xcalloc(nlast + 1, sizeof *out->certs);
    for (size_t i = 0; i < count; i++) {
        size_t at = last_for(last, nlast, all[i].block->id);
        if (at < nlast && last[at] == &all[i]) {
            add_to(out, &all[i]);
        }
    }

    *records = (uint32_t)count;
    free(last);
    free(all);
    return at_block_set_fits(out);
}

/* ---- what a worker does with the blocks it keeps ---- */

/**
 * Finds the last block for an ID that an admin really signed. Whoever sent the
 * set may be the one that is to be refused, so nothing else in it counts.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param s        the blocks
 * @param id       the ID
 * @param now      the time now
 * @param who      set to who signed it
 * @return         the block, or NULL if there is none
 */
static const at_block *last_signed(at_tls *tls, const char *cluster, const at_block_set *s, const char *id, uint64_t now, at_signer *who) {
    const at_block *last = NULL;
    for (uint32_t i = 0; i < s->nblocks; i++) {
        const at_block *b = &s->blocks[i];
        at_signer       signer;
        if (strcmp(b->id, id) != 0 || (last && b->at < last->at)) {
            continue;
        }

        if (!at_block_check(tls, cluster, b, at_block_cert(s, b), &signer) || !at_block_in_time(b, &signer, now)) {
            continue;
        }
        last = b;
        *who = signer;
    }
    return last;
}

/**
 * Tells whether a block blocks a certificate.
 * @param b     the block, or NULL
 * @param made  when the certificate was made
 * @return      nonzero if it does
 */
static int covers(const at_block *b, uint64_t made) {
    return b && b->blocked && b->until >= made;
}

/**
 * Checks whether the blocks that a worker keeps block a certificate.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param kept     the blocks, encoded; empty if there are none
 * @param id       the certificate's ID
 * @param made     when it was made
 * @param now      the time now
 * @return         nonzero if it is blocked
 */
int at_block_refuses(at_tls *tls, const char *cluster, const at_buf *kept, const char *id, uint64_t made, uint64_t now) {
    at_arena     arena = { 0 };
    at_block_set s;
    at_signer    who;
    int          refused = kept->len && at_decode_block_set(&arena, kept->data, kept->len, &s) == AT_OK && covers(last_signed(tls, cluster, &s, id, now, &who), made);
    at_arena_free(&arena);
    return refused;
}

/**
 * Puts one block in the place of those that a set has for the same ID.
 * @param s     the set
 * @param b     the block
 * @param cert  the certificate of who signed it
 * @param out   set to the new set, encoded
 * @return      nonzero on success
 */
static int replace_in(const at_block_set *s, const at_block *b, const at_cert *cert, at_buf *out) {
    at_block_set merged = { at_xcalloc(s->nblocks + 1, sizeof *s->blocks), 0, at_xcalloc(s->ncerts + 1, sizeof *s->certs), 0 };
    for (uint32_t i = 0; i < s->nblocks; i++) {
        if (strcmp(s->blocks[i].id, b->id) == 0) {
            continue;
        }
        merged.blocks[merged.nblocks++] = s->blocks[i];
    }
    merged.blocks[merged.nblocks++] = *b;

    /* The certificate may be there already, as that admin signed others. */
    for (uint32_t i = 0; i < s->ncerts; i++) {
        merged.certs[merged.ncerts++] = s->certs[i];
    }
    if (!at_block_cert(s, b)) {
        merged.certs[merged.ncerts++] = *cert;
    }

    int ok = at_encode_block_set(out, &merged) == AT_OK && out->len <= AT_MAX_BLOCK_SET;
    at_block_set_free(&merged);
    return ok;
}

/**
 * Checks whether what a refused master brings undoes the block of its
 * certificate: it has a later one for that ID, which an admin signed who is
 * not blocked, as far as we know. Nothing else that it brings is taken.
 * @param tls      our certificates
 * @param cluster  our cluster's name
 * @param kept     the blocks that we keep, encoded
 * @param brought  those that the master sent, encoded
 * @param id       the ID in its certificate
 * @param made     when its certificate was made
 * @param now      the time now
 * @param out      an empty buffer, set to what to keep from now on; to be freed
 * @return         nonzero if the block is undone
 */
int at_block_lift(at_tls *tls, const char *cluster, const at_buf *kept, const at_buf *brought, const char *id, uint64_t made, uint64_t now, at_buf *out) {
    at_arena     arena = { 0 };
    at_block_set ours, theirs;
    at_signer    who, admin;
    int          lifted = 0;
    if (at_decode_block_set(&arena, kept->data, kept->len, &ours) == AT_OK && at_decode_block_set(&arena, brought->data, brought->len, &theirs) == AT_OK) {
        const at_block *was = last_signed(tls, cluster, &ours, id, now, &who);
        const at_block *is  = last_signed(tls, cluster, &theirs, id, now, &admin);

        /* Times are in seconds: a block may be undone within the same one. */
        lifted = is && !covers(is, made) && (!was || is->at >= was->at);
        lifted = lifted && !covers(last_signed(tls, cluster, &ours, admin.id, now, &who), admin.made);
        lifted = lifted && replace_in(&ours, is, at_block_cert(&theirs, is), out);
    }
    at_arena_free(&arena);
    return lifted;
}
