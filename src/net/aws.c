#include "net/aws.h"

#include "core/util.h"

#include <mbedtls/base64.h>
#include <psa/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define SUFFIX    ".amazonaws.com"
#define SUFFIX_CN ".amazonaws.com.cn" /* China's */

/**
 * Finds the address of Amazon's API for one of its registries, which are
 * called ACCOUNT.dkr.ecr.REGION.amazonaws.com: ecr.REGION.amazonaws.com.
 * @param registry  the registry
 * @param region    set to its region
 * @param host      set to the API's address
 * @return          nonzero if it is one of Amazon's registries
 */
int at_aws_api(const char *registry, char region[AT_REGISTRY_MAX + 1], char host[AT_REGISTRY_MAX + 1]) {
    const char *at  = strstr(registry, ".dkr.ecr.");
    size_t      len = strlen(registry);
    if (!at || at == registry || len > AT_REGISTRY_MAX) {
        return 0;
    }

    /* The region is what is between ".dkr.ecr." and the suffix. */
    const char *start  = at + strlen(".dkr.ecr.");
    const char *suffix = strstr(start, ".");
    int         ok     = suffix && suffix > start && (strcmp(suffix, SUFFIX) == 0 || strcmp(suffix, SUFFIX_CN) == 0);
    if (!ok) {
        return 0;
    }
    snprintf(region, AT_REGISTRY_MAX + 1, "%.*s", (int)(suffix - start), start);
    snprintf(host, AT_REGISTRY_MAX + 1, "ecr.%s", start);
    return 1;
}

/**
 * Computes HMAC-SHA256.
 * @param key   the key
 * @param klen  its length
 * @param data  what to sign
 * @param len   its length
 * @param out   set to the result
 * @return      nonzero on success
 */
static int hmac(const uint8_t *key, size_t klen, const void *data, size_t len, uint8_t out[32]) {
    psa_key_attributes_t a  = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t         id = 0;
    size_t               n  = 0;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&a, PSA_BYTES_TO_BITS(klen));
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));

    if (psa_crypto_init() != PSA_SUCCESS || psa_import_key(&a, key, klen, &id) != PSA_SUCCESS) {
        return 0;
    }
    int ok = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, len, out, 32, &n) == PSA_SUCCESS && n == 32;
    psa_destroy_key(id);
    return ok;
}

/**
 * Computes SHA-256, in hexadecimal digits.
 * @param data  what to hash
 * @param len   its length
 * @param out   set to the hash
 * @return      nonzero on success
 */
static int sha256_hex(const void *data, size_t len, char out[65]) {
    uint8_t hash[32];
    size_t  n  = 0;
    int     ok = psa_crypto_init() == PSA_SUCCESS && psa_hash_compute(PSA_ALG_SHA_256, data, len, hash, sizeof hash, &n) == PSA_SUCCESS;
    at_to_hex(out, hash, sizeof hash);
    return ok;
}

/**
 * Writes the request as Signature Version 4 has it signed: its method, path,
 * query, headers, the names of those, and the hash of its body, a line each.
 * @param r    the request
 * @param out  set to it
 * @return     nonzero on success
 */
static int canonical(const at_aws_request *r, at_buf *out) {
    char hash[65];
    at_buf_printf(out, "%s\n/\n\n", r->method);
    for (size_t i = 0; i < r->nheaders; i++) {
        at_buf_printf(out, "%s:%s\n", r->headers[i].name, r->headers[i].value);
    }

    /* Then the names again, after an empty line. */
    at_buf_printf(out, "\n");
    for (size_t i = 0; i < r->nheaders; i++) {
        at_buf_printf(out, "%s%s", i ? ";" : "", r->headers[i].name);
    }
    int ok = sha256_hex(r->body, r->len, hash);
    at_buf_printf(out, "\n%s", hash);
    return ok;
}

/**
 * Signs a request with Signature Version 4: the key is derived from the
 * secret, the day, the region and the service, and signs what describes the
 * request.
 * @param r    the request
 * @param out  set to the signature, in hexadecimal digits
 * @return     nonzero on success
 */
int at_aws_signature(const at_aws_request *r, char out[65]) {
    at_buf  request = { 0 }, text = { 0 }, secret = { 0 };
    char    hash[65];
    uint8_t key[32], signature[32];
    int     ok = canonical(r, &request) && sha256_hex(request.data, request.len, hash);
    at_buf_printf(&text, "AWS4-HMAC-SHA256\n%s\n%.8s/%s/%s/aws4_request\n%s", r->when, r->when, r->region, r->service, hash);

    /* Each step's result is the key of the next. */
    at_buf_printf(&secret, "AWS4%s", r->secret);
    ok = ok && hmac(secret.data, secret.len, r->when, 8, key);
    ok = ok && hmac(key, sizeof key, r->region, strlen(r->region), key);
    ok = ok && hmac(key, sizeof key, r->service, strlen(r->service), key);
    ok = ok && hmac(key, sizeof key, "aws4_request", 12, key);
    ok = ok && hmac(key, sizeof key, text.data, text.len, signature);

    at_to_hex(out, signature, sizeof signature);
    at_buf_free(&request);
    at_buf_free(&text);
    at_buf_free(&secret);
    return ok;
}

/**
 * Makes the headers of a request for a password, besides Host and
 * Content-Type, which are signed too. The body is "{}".
 * @param key      the access key: an AT_LOGIN_AWS login
 * @param now      the time
 * @param headers  set to the headers, each ending in "\r\n"
 * @param size     room in headers
 * @return         nonzero on success
 */
int at_aws_ask(const at_login *key, time_t now, char *headers, size_t size) {
    char             region[AT_REGISTRY_MAX + 1], host[AT_REGISTRY_MAX + 1], when[17], signature[65];
    const struct tm *tm = gmtime(&now);
    if (!at_aws_api(key->registry, region, host) || !tm || !strftime(when, sizeof when, "%Y%m%dT%H%M%SZ", tm)) {
        return 0;
    }

    at_aws_header signed_headers[] = {
        { "content-type", AT_AWS_TYPE   },
        { "host",         host          },
        { "x-amz-date",   when          },
        { "x-amz-target", AT_AWS_TARGET }
    };
    at_aws_request r = { key->password, when, region, "ecr", "POST", signed_headers, 4, "{}", 2 };
    if (!at_aws_signature(&r, signature)) {
        return 0;
    }
    int n = snprintf(headers, size, "X-Amz-Date: %s\r\nX-Amz-Target: %s\r\nAuthorization: AWS4-HMAC-SHA256 Credential=%s/%.8s/%s/ecr/aws4_request, SignedHeaders=content-type;host;x-amz-date;x-amz-target, Signature=%s\r\n", when, AT_AWS_TARGET, key->username, when, region, signature);
    return n > 0 && (size_t)n < size;
}

/**
 * Reads why Amazon refused: its answer has a "message", or "Message".
 * @param root   the answer
 * @param why    set to the reason
 * @param wsize  room in why
 * @return       0
 */
static int refused(yyjson_val *root, char *why, size_t wsize) {
    const char *message = yyjson_get_str(yyjson_obj_get(root, "message"));
    message             = message ? message : yyjson_get_str(yyjson_obj_get(root, "Message"));
    snprintf(why, wsize, "Amazon refused the key: %s", message ? message : "it does not say why");
    return 0;
}

/**
 * Splits "USERNAME:PASSWORD".
 * @param text      the text, which need not end in a zero
 * @param n         its length
 * @param username  set to the username
 * @param usize     room in username
 * @param password  set to the password
 * @param psize     room in password
 * @return          nonzero if there is a colon, and both fit
 */
static int split(const unsigned char *text, size_t n, char *username, size_t usize, char *password, size_t psize) {
    const unsigned char *colon = memchr(text, ':', n);
    size_t               ulen  = colon ? (size_t)(colon - text) : 0;
    if (!colon || ulen >= usize || n - ulen > psize) {
        return 0;
    }
    snprintf(username, usize, "%.*s", (int)ulen, (const char *)text);
    snprintf(password, psize, "%.*s", (int)(n - ulen - 1), (const char *)colon + 1);
    return 1;
}

/**
 * Reads the password in Amazon's answer: its "authorizationToken" is
 * "USERNAME:PASSWORD" in base64.
 * @param json      the answer
 * @param len       its length
 * @param username  set to the username, "AWS"
 * @param usize     room in username
 * @param password  set to the password
 * @param psize     room in password
 * @param why       set to what is wrong, if there is no password
 * @param wsize     room in why
 * @return          nonzero if there is one
 */
int at_aws_answer(const char *json, size_t len, char *username, size_t usize, char *password, size_t psize, char *why, size_t wsize) {
    yyjson_doc *doc   = yyjson_read(json, len, 0);
    yyjson_val *root  = yyjson_doc_get_root(doc);
    yyjson_val *first = yyjson_arr_get_first(yyjson_obj_get(root, "authorizationData"));
    const char *token = yyjson_get_str(yyjson_obj_get(first, "authorizationToken"));
    if (!token) {
        int r = refused(root, why, wsize);
        yyjson_doc_free(doc);
        return r;
    }

    /* It decodes to the username, a colon and the password. */
    size_t         n = 0, size = strlen(token);
    unsigned char *plain = at_xcalloc(1, size + 1);
    int            ok    = mbedtls_base64_decode(plain, size, &n, (const unsigned char *)token, size) == 0;
    ok                   = ok && split(plain, n, username, usize, password, psize);
    if (!ok) {
        snprintf(why, wsize, "Amazon's answer has no password that can be read");
    }

    free(plain);
    yyjson_doc_free(doc);
    return ok;
}
