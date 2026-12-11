#include "net/password.h"

#include <psa/crypto.h>
#include <stdio.h>
#include <string.h>

#define ITERATIONS     200000u
#define ITERATIONS_MAX 2000000u
#define SALT           16
#define HASH           32

/**
 * Scrambles a password: PBKDF2 with HMAC-SHA-256 (RFC 8018).
 *
 * @param password  the password
 * @param n         how often to repeat it, which makes it slow
 * @param salt      makes the result differ between equal passwords
 * @param out       set to the result
 * @return          nonzero on success
 */
static int scramble(const char *password, unsigned n, const uint8_t salt[SALT], uint8_t out[HASH]) {
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;

    int ok = psa_crypto_init() == PSA_SUCCESS && psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256)) == PSA_SUCCESS;
    ok     = ok && psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, n) == PSA_SUCCESS;
    ok     = ok && psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, SALT) == PSA_SUCCESS;
    ok     = ok && psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD, (const uint8_t *)password, strlen(password)) == PSA_SUCCESS;
    ok     = ok && psa_key_derivation_output_bytes(&op, out, HASH) == PSA_SUCCESS;
    psa_key_derivation_abort(&op);
    return ok;
}

/**
 * Writes bytes as hexadecimal digits.
 *
 * @param out   set to the digits
 * @param data  the bytes
 * @param n     how many
 */
static void to_hex(char *out, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        snprintf(out + 2 * i, 3, "%02x", data[i]);
    }
}

/**
 * Reads bytes from hexadecimal digits.
 *
 * @param out  set to the bytes
 * @param n    how many there must be
 * @param hex  the digits
 * @return     nonzero if they are valid
 */
static int from_hex(uint8_t *out, size_t n, const char *hex) {
    if (strlen(hex) != 2 * n) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned byte;
        if (sscanf(hex + 2 * i, "%2x", &byte) != 1) {
            return 0;
        }
        out[i] = (uint8_t)byte;
    }
    return 1;
}

/**
 * Scrambles a new password.
 *
 * @param password  the password
 * @param out       set to the result, as text
 * @return          nonzero on success
 */
int at_password_hash(const char *password, char out[AT_PASSWORD_HASH]) {
    uint8_t salt[SALT], hash[HASH];
    char    salt_hex[2 * SALT + 1], hash_hex[2 * HASH + 1];
    if (psa_crypto_init() != PSA_SUCCESS || psa_generate_random(salt, sizeof salt) != PSA_SUCCESS || !scramble(password, ITERATIONS, salt, hash)) {
        return 0;
    }
    to_hex(salt_hex, salt, SALT);
    to_hex(hash_hex, hash, HASH);
    snprintf(out, AT_PASSWORD_HASH, "pbkdf2-sha256 %u %s %s", ITERATIONS, salt_hex, hash_hex);
    return 1;
}

/**
 * Checks a password.
 *
 * @param hash      the scrambled one
 * @param password  what someone typed
 * @return          nonzero if they are the same
 */
int at_password_check(const char *hash, const char *password) {
    unsigned n;
    char     salt_hex[2 * SALT + 1], hash_hex[2 * HASH + 1];
    uint8_t  salt[SALT], expected[HASH], got[HASH];
    if (sscanf(hash, "pbkdf2-sha256 %9u %32[0-9a-f] %64[0-9a-f]", &n, salt_hex, hash_hex) != 3 || n < 1 || n > ITERATIONS_MAX) {
        return 0;
    }
    if (!from_hex(salt, SALT, salt_hex) || !from_hex(expected, HASH, hash_hex) || !scramble(password, n, salt, got)) {
        return 0;
    }

    /* The time it takes must not tell how much of it is right. */
    unsigned differs = 0;
    for (size_t i = 0; i < HASH; i++) {
        differs |= (unsigned)(expected[i] ^ got[i]);
    }
    return !differs;
}

/**
 * Names the document with the password of a supervisor's web page.
 *
 * @param id   the supervisor's ID
 * @param out  set to the name, which is not a valid one if the ID is too long
 */
void at_password_name(const char *id, char out[AT_PASSWORD_NAME]) {
    int usual = strcmp(id, AT_SERVICES) == 0;
    snprintf(out, AT_PASSWORD_NAME, "%s%s%s", AT_PASSWORD_DOCUMENT, usual ? "" : ".", usual ? "" : id);
}

/**
 * Checks whether a document has the password of a web page.
 *
 * @param name  the document's name
 * @return      nonzero if it has
 */
int at_password_is_name(const char *name) {
    size_t n = strlen(AT_PASSWORD_DOCUMENT);
    return strncmp(name, AT_PASSWORD_DOCUMENT, n) == 0 && (name[n] == '\0' || name[n] == '.');
}
