#include "net/program.h"

#include "core/util.h"
#include "net/tls.h"

#include <mbedtls/pk.h>
#include <psa/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEXT_(x) #x
#define TEXT(x)  TEXT_(x)

#ifdef _WIN32
#define OS "windows"
#else
#define OS "linux"
#endif
#if defined(__x86_64__)
#define ARCH "amd64"
#elif defined(__aarch64__)
#define ARCH "arm64"
#else
#define ARCH "other"
#endif

#ifndef ATLAS_RELEASE /* CMake tells */
#define ATLAS_RELEASE "0"
#endif

/* What every Atlas program contains, for others to find in its file. */
#define MARKER_START "atlas-program release="
#define MARKER       MARKER_START ATLAS_RELEASE " platform=" OS "-" ARCH " protocol=" TEXT(AT_PROTOCOL_VERSION) " oldest=" TEXT(AT_PROTOCOL_OLDEST) " state=" TEXT(AT_STATE_VERSION) " state-oldest=" TEXT(AT_STATE_OLDEST) " "

#define MARKER_MAX 256

/* So that nothing else the CA signs, such as a certificate, can pass for this. */
#define PURPOSE "ATLAS PROGRAM\n"

/**
 * Reads a marker.
 * @param p     set to what it says
 * @param text  the marker
 * @return      nonzero if it is one
 */
static int read_marker(at_program_file *p, const char *text) {
    unsigned protocol, oldest, state, state_oldest;
    if (sscanf(text, "atlas-program release=%63[^ ] platform=%63[^ ] protocol=%5u oldest=%5u state=%5u state-oldest=%5u ", p->release, p->platform, &protocol, &oldest, &state, &state_oldest) != 6) {
        return 0;
    }

    p->info.release      = p->release;
    p->info.platform     = p->platform;
    p->info.protocol     = (uint16_t)protocol;
    p->info.oldest       = (uint16_t)oldest;
    p->info.state        = (uint16_t)state;
    p->info.state_oldest = (uint16_t)state_oldest;
    return at_id_valid(p->release) && at_id_valid(p->platform);
}

/**
 * Describes this program, but for its hash and size.
 * @param p  set to the description
 */
void at_program_describe(at_program_file *p) {
    memset(p, 0, sizeof *p);
    read_marker(p, MARKER);
}

/**
 * Finds the marker in a program.
 * @param p     set to what it says
 * @param data  the program
 * @param len   its length
 * @return      nonzero if there is one
 */
static int find_marker(at_program_file *p, const char *data, size_t len) {
    const size_t start = sizeof MARKER_START - 1;
    const char  *end   = data + len;
    for (const char *at = data; (size_t)(end - at) > start && (at = memchr(at, 'a', (size_t)(end - at) - start)) != NULL; at++) {
        if (memcmp(at, MARKER_START, start) != 0) {
            continue;
        }

        /* A copy that ends in a zero, for sscanf. */
        char   text[MARKER_MAX] = "";
        size_t n                = (size_t)(end - at) < sizeof text - 1 ? (size_t)(end - at) : sizeof text - 1;
        memcpy(text, at, n);
        if (read_marker(p, text)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Reads a program's file.
 * @param p     set to what it is
 * @param path  the file
 * @return      nonzero if it is an Atlas program
 */
int at_program_read(at_program_file *p, const char *path) {
    size_t len = 0, n = 0;
    char  *data = at_read_file(path, AT_PROGRAM_MAX, &len);
    memset(p, 0, sizeof *p);
    if (!data) {
        return 0;
    }

    p->info.size = (uint32_t)len;
    int ok       = psa_crypto_init() == PSA_SUCCESS && find_marker(p, data, len);
    ok           = ok && psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)data, len, p->info.hash, AT_HASH, &n) == PSA_SUCCESS;
    free(data);
    return ok;
}

/* ---- signatures ---- */

/**
 * Computes what is signed.
 * @param p     the program
 * @param hash  set to the hash of all that is known of it
 * @return      nonzero on success
 */
static int hash_to_sign(const at_program *p, uint8_t hash[AT_HASH]) {
    at_buf     b        = { 0 };
    at_program plain    = *p;
    plain.signature     = NULL;
    plain.signature_len = 0;

    int ok = at_encode_program(&b, &plain) == AT_OK && at_ca_hash(PURPOSE, &b, hash);
    at_buf_free(&b);
    return ok;
}

/**
 * Computes the hash that the CA signs: of what something is for, so that
 * nothing it signs can pass for something else, and then of the thing.
 * @param purpose  what it is for
 * @param b        the thing, encoded
 * @param hash     set to the hash
 * @return         nonzero on success
 */
int at_ca_hash(const char *purpose, const at_buf *b, uint8_t hash[AT_HASH]) {
    at_buf all = { 0 };
    size_t n   = 0;
    at_buf_add(&all, purpose, strlen(purpose));
    at_buf_add(&all, b->data, b->len);
    int ok = psa_crypto_init() == PSA_SUCCESS && psa_hash_compute(PSA_ALG_SHA_256, all.data, all.len, hash, AT_HASH, &n) == PSA_SUCCESS;
    at_buf_free(&all);
    return ok;
}

/**
 * Signs a program.
 * @param p          the program; its signature is set
 * @param ca_dir     the CA's directory
 * @param signature  room for the signature, which must stay
 * @return           nonzero on success
 */
int at_program_sign(at_program *p, const char *ca_dir, uint8_t signature[AT_MAX_SIGNATURE]) {
    uint8_t hash[AT_HASH];
    size_t  len = 0;
    int     ok  = hash_to_sign(p, hash) && at_ca_sign(ca_dir, hash, signature, &len);

    p->signature     = signature;
    p->signature_len = (uint32_t)len;
    return ok;
}

/**
 * Signs a hash with the CA's key.
 * @param ca_dir     the CA's directory
 * @param hash       what to sign
 * @param signature  set to the signature
 * @param len        set to its length
 * @return           nonzero on success
 */
int at_ca_sign(const char *ca_dir, const uint8_t hash[AT_HASH], uint8_t signature[AT_MAX_SIGNATURE], size_t *len) {
    char path[1024];
    snprintf(path, sizeof path, "%s/ca-key.pem", ca_dir);
    return at_key_sign(path, hash, signature, len);
}

/**
 * Signs a hash with a key.
 * @param path       the key's file
 * @param hash       what to sign
 * @param signature  set to the signature
 * @param len        set to its length
 * @return           nonzero on success
 */
int at_key_sign(const char *path, const uint8_t hash[AT_HASH], uint8_t signature[AT_MAX_SIGNATURE], size_t *len) {
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);

    int ok = mbedtls_pk_parse_keyfile(&key, path, NULL) == 0;
    ok     = ok && mbedtls_pk_sign(&key, MBEDTLS_MD_SHA256, hash, AT_HASH, signature, AT_MAX_SIGNATURE, len) == 0;
    mbedtls_pk_free(&key);
    return ok;
}

/**
 * Checks whether a program is signed by our cluster's CA.
 * @param p    the program
 * @param net  the network, with our certificates
 * @return     nonzero if it is
 */
int at_program_signed(const at_program *p, const at_net *net) {
    uint8_t hash[AT_HASH];
    at_tls *tls = at_net_tls(net);
    return tls && p->signature_len && hash_to_sign(p, hash) && at_tls_signed(tls, hash, p->signature, p->signature_len);
}
