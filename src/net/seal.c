#include "net/seal.h"

#include "core/util.h"

#include <psa/crypto.h>
#include <stdlib.h>

#define NONCE 12
#define TAG   16
#define ALG   PSA_ALG_GCM

/**
 * Makes a key.
 *
 * @param key  set to the key
 * @return     nonzero on success
 */
int at_seal_make_key(uint8_t key[AT_SEAL_KEY]) {
    return psa_crypto_init() == PSA_SUCCESS && psa_generate_random(key, AT_SEAL_KEY) == PSA_SUCCESS;
}

/**
 * Gives mbedTLS a key.
 *
 * @param key    the key
 * @param usage  what it is for
 * @param id     set to what mbedTLS calls it
 * @return       nonzero on success
 */
static int import(const uint8_t key[AT_SEAL_KEY], psa_key_usage_t usage, psa_key_id_t *id) {
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_algorithm(&a, ALG);
    psa_set_key_usage_flags(&a, usage);
    return psa_crypto_init() == PSA_SUCCESS && psa_import_key(&a, key, AT_SEAL_KEY, id) == PSA_SUCCESS;
}

/**
 * Encrypts data, with AES-256-GCM.
 *
 * @param key   the key
 * @param data  the data
 * @param len   its length
 * @param out   set to a random number, followed by the encrypted data
 * @return      nonzero on success
 */
int at_seal(const uint8_t key[AT_SEAL_KEY], const void *data, size_t len, at_buf *out) {
    psa_key_id_t id;
    uint8_t      nonce[NONCE];
    if (!import(key, PSA_KEY_USAGE_ENCRYPT, &id)) {
        return 0;
    }

    size_t   room = len + TAG, n = 0;
    uint8_t *sealed = at_xcalloc(1, room);
    int      ok     = psa_generate_random(nonce, sizeof nonce) == PSA_SUCCESS;
    ok              = ok && psa_aead_encrypt(id, ALG, nonce, sizeof nonce, NULL, 0, data, len, sealed, room, &n) == PSA_SUCCESS;
    psa_destroy_key(id);

    out->len = 0;
    if (ok) {
        at_buf_add(out, nonce, sizeof nonce);
        at_buf_add(out, sealed, n);
    }
    free(sealed);
    return ok;
}

/**
 * Decrypts what at_seal has made.
 *
 * @param key   the key
 * @param data  what it has made
 * @param len   its length
 * @param out   set to the data
 * @return      nonzero on success; not if the key is another one, or if the
 *              data was changed
 */
int at_unseal(const uint8_t key[AT_SEAL_KEY], const uint8_t *data, size_t len, at_buf *out) {
    psa_key_id_t id;
    if (len < NONCE + TAG || !import(key, PSA_KEY_USAGE_DECRYPT, &id)) {
        return 0;
    }

    size_t   n     = 0;
    uint8_t *plain = at_xcalloc(1, len);
    int      ok    = psa_aead_decrypt(id, ALG, data, NONCE, NULL, 0, data + NONCE, len - NONCE, plain, len, &n) == PSA_SUCCESS;
    psa_destroy_key(id);

    out->len = 0;
    if (ok) {
        at_buf_add(out, plain, n);
    }
    free(plain);
    return ok;
}
