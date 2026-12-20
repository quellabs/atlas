#include "net/password.h"

#include "core/util.h"

#include <psa/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROUNDS     600000u   /* OWASP's advice for PBKDF2 with HMAC-SHA-256 */
#define ROUNDS_MAX 10000000u /* what a check takes from a hash */
#define SALT       16
#define HASH       32 /* one block of HMAC-SHA-256, so PBKDF2 has one too */
#define FORMAT     "pbkdf2-sha256 %9u %32[0-9a-f] %64[0-9a-f]"

/* A check that goes in steps: PBKDF2 for one block (RFC 8018, 5.2). */
struct at_password_check {
    psa_key_id_t key;            /* the password, as an HMAC key */
    uint8_t      u[HASH];        /* the last round's result */
    uint8_t      t[HASH];        /* all rounds' results, XORed */
    uint8_t      expected[HASH]; /* what it should come to */
    unsigned     left;           /* rounds to go */
    int          wrong;          /* nothing to compare with: it fails */
};

/**
 * Makes a password an HMAC-SHA-256 key.
 * @param password  the password
 * @param len       its length; not 0
 * @param key       set to the key
 * @return          nonzero on success
 */
static int import_key(const uint8_t *password, size_t len, psa_key_id_t *key) {
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&a, len * 8);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    return psa_crypto_init() == PSA_SUCCESS && psa_import_key(&a, password, len, key) == PSA_SUCCESS;
}

/**
 * Computes HMAC-SHA-256 with a key.
 * @param key  the key
 * @param in   the message
 * @param len  its length
 * @param out  set to the result
 * @return     nonzero on success
 */
static int hmac(psa_key_id_t key, const uint8_t *in, size_t len, uint8_t out[HASH]) {
    size_t n = 0;
    return psa_mac_compute(key, PSA_ALG_HMAC(PSA_ALG_SHA_256), in, len, out, HASH, &n) == PSA_SUCCESS && n == HASH;
}

/**
 * Starts PBKDF2: the first round, U1 = HMAC(password, salt || 1).
 * @param c         the check
 * @param password  the password
 * @param salt      the salt
 * @param salt_len  its length
 * @param rounds    how many rounds in all; at least 1
 * @return          nonzero on success
 */
static int begin(at_password_check *c, const char *password, const uint8_t *salt, size_t salt_len, unsigned rounds) {
    uint8_t first[SALT + 4] = { 0 };
    size_t  len             = strlen(password);
    if (!len || salt_len > SALT || !import_key((const uint8_t *)password, len, &c->key)) {
        return 0;
    }

    /* The number of the block, big-endian: there is one. */
    memcpy(first, salt, salt_len);
    first[salt_len + 3] = 1;
    if (!hmac(c->key, first, salt_len + 4, c->u)) {
        return 0;
    }
    memcpy(c->t, c->u, HASH);
    c->left = rounds - 1;
    return 1;
}

/**
 * Does some of the rounds that are left: Ui = HMAC(password, Ui-1), XORed
 * into the result.
 * @param c       the check
 * @param rounds  at most how many
 * @return        nonzero on success
 */
static int go_on(at_password_check *c, unsigned rounds) {
    for (; rounds && c->left; rounds--, c->left--) {
        uint8_t next[HASH];
        if (!hmac(c->key, c->u, HASH, next)) {
            return 0;
        }
        memcpy(c->u, next, HASH);
        for (size_t i = 0; i < HASH; i++) {
            c->t[i] ^= next[i];
        }
    }
    return 1;
}

/**
 * Derives a key from a password with PBKDF2-HMAC-SHA-256, all at once.
 * @param password  the password; not empty
 * @param salt      the salt
 * @param salt_len  its length: at most 16 bytes
 * @param rounds    how many rounds; at least 1
 * @param out       set to the result
 * @return          nonzero on success
 */
int at_password_derive(const char *password, const uint8_t *salt, size_t salt_len, unsigned rounds, uint8_t out[32]) {
    at_password_check c  = { 0 };
    int               ok = rounds >= 1 && begin(&c, password, salt, salt_len, rounds) && go_on(&c, c.left);
    if (ok) {
        memcpy(out, c.t, HASH);
    }
    psa_destroy_key(c.key);
    memset(&c, 0, sizeof c);
    return ok;
}

/**
 * Scrambles a new password.
 * @param password  the password
 * @param out       set to the result, as text
 * @return          nonzero on success
 */
int at_password_hash(const char *password, char out[AT_PASSWORD_HASH]) {
    uint8_t salt[SALT], hash[HASH];
    char    salt_hex[2 * SALT + 1], hash_hex[2 * HASH + 1];
    if (psa_crypto_init() != PSA_SUCCESS || psa_generate_random(salt, sizeof salt) != PSA_SUCCESS || !at_password_derive(password, salt, SALT, ROUNDS, hash)) {
        return 0;
    }
    at_to_hex(salt_hex, salt, SALT);
    at_to_hex(hash_hex, hash, HASH);
    snprintf(out, AT_PASSWORD_HASH, "pbkdf2-sha256 %u %s %s", ROUNDS, salt_hex, hash_hex);
    return 1;
}

/**
 * Reads a scrambled password.
 * @param hash    the text
 * @param rounds  set to how many rounds it took
 * @param salt    set to its salt
 * @param result  set to what it came to
 * @return        nonzero if it is one
 */
static int parse(const char *hash, unsigned *rounds, uint8_t salt[SALT], uint8_t result[HASH]) {
    char salt_hex[2 * SALT + 1], hash_hex[2 * HASH + 1];
    int  end = 0;
    if (sscanf(hash, FORMAT "%n", rounds, salt_hex, hash_hex, &end) != 3 || hash[end] != '\0') {
        return 0;
    }
    if (*rounds < 1 || *rounds > ROUNDS_MAX || strlen(salt_hex) != 2 * SALT || strlen(hash_hex) != 2 * HASH) {
        return 0;
    }
    return at_from_hex(salt, SALT, salt_hex) && at_from_hex(result, HASH, hash_hex);
}

/**
 * Checks that a text is a scrambled password, as at_password_hash makes one.
 * @param hash  the text
 * @return      nonzero if it is
 */
int at_password_valid(const char *hash) {
    unsigned rounds;
    uint8_t  salt[SALT], result[HASH];
    return parse(hash, &rounds, salt, result);
}

/**
 * Gives a scrambled password that no password matches, which takes as long
 * to check as a real one: for a name without an account, so that the time
 * does not tell which names have one.
 * @param out  set to it
 */
void at_password_decoy(char out[AT_PASSWORD_HASH]) {
    snprintf(out, AT_PASSWORD_HASH, "pbkdf2-sha256 %u %032d %064d", ROUNDS, 0, 0);
}

/**
 * Starts checking a password. If the hash is not valid, the first step fails
 * at once: to take the time of a real check, check against a valid one.
 * @param hash      the scrambled one
 * @param password  what someone typed
 * @return          the check, to be freed
 */
at_password_check *at_password_check_start(const char *hash, const char *password) {
    at_password_check *c = at_xcalloc(1, sizeof *c);
    unsigned           rounds;
    uint8_t            salt[SALT];
    if (!parse(hash, &rounds, salt, c->expected) || !begin(c, password, salt, SALT, rounds)) {
        c->wrong = 1;
        c->left  = 0;
    }
    return c;
}

/**
 * Takes a step in checking a password.
 * @param c       the check
 * @param rounds  at most how many rounds of PBKDF2
 * @return        -1 if there is more to do, 1 if the password is right, 0 if
 *                not
 */
int at_password_check_step(at_password_check *c, unsigned rounds) {
    if (c->wrong || !go_on(c, rounds)) {
        return 0;
    }
    if (c->left) {
        return -1;
    }

    /* The time it takes must not tell how much of it is right. */
    unsigned differs = 0;
    for (size_t i = 0; i < HASH; i++) {
        differs |= (unsigned)(c->expected[i] ^ c->t[i]);
    }
    return !differs;
}

/**
 * Frees a check, and forgets the password.
 * @param c  the check, or NULL
 */
void at_password_check_free(at_password_check *c) {
    if (!c) {
        return;
    }
    psa_destroy_key(c->key);
    memset(c, 0, sizeof *c);
    free(c);
}
