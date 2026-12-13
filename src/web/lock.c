#include "web/lock.h"

#include "core/util.h"
#include "net/password.h"

#include <stdio.h>
#include <string.h>

#define LOGINS_MAX   32
#define GUESSERS_MAX 64
#define FREE_GUESSES 3     /* before one has to wait */
#define WAIT_MAX_MS  60000 /* between guesses */
#define WINDOW_MS    10000
#define WINDOW_MAX   10 /* guesses in that time, by anyone: checking one is slow */

static char password[AT_PASSWORD_HASH]; /* scrambled; "" if there is none */

/* Someone who has logged in. */
static struct {
    char     token[AT_TOKEN_LEN + 1]; /* "" = not in use */
    uint64_t used;
} logins[LOGINS_MAX];

/* An address from which the password was wrong. */
static struct {
    char     who[64];
    unsigned wrong;
    uint64_t next; /* when it may try again */
} guessers[GUESSERS_MAX];

static uint64_t window_start;
static unsigned window_guesses;

/**
 * Sets the password. Another one than before logs everyone out.
 * @param hash  the password, scrambled
 * @param len   its length
 */
void at_lock_set(const char *hash, size_t len) {
    if (len >= sizeof password || (strlen(password) == len && memcmp(password, hash, len) == 0)) {
        return;
    }
    memcpy(password, hash, len);
    password[len] = '\0';
    memset(logins, 0, sizeof logins);
}

/**
 * Tells whether there is a password.
 * @return  nonzero if there is
 */
int at_lock_is_set(void) {
    return password[0] != '\0';
}

/* ---- logging in ---- */

/**
 * Finds what we know of an address, or else the place to keep that.
 * @param who  the address
 * @return     its index
 */
static size_t find_guesser(const char *who) {
    size_t oldest = 0;
    for (size_t i = 0; i < GUESSERS_MAX; i++) {
        if (strcmp(guessers[i].who, who) == 0) {
            return i;
        }
        if (guessers[i].next < guessers[oldest].next) {
            oldest = i;
        }
    }
    return oldest;
}

/**
 * Notes a wrong password.
 * @param who  the address that it came from
 * @param now  the time
 */
static void note_wrong(const char *who, uint64_t now) {
    size_t i = find_guesser(who);
    if (strcmp(guessers[i].who, who) != 0) {
        snprintf(guessers[i].who, sizeof guessers[i].who, "%s", who);
        guessers[i].wrong = 0;
    }

    /* One second, two, four, and so on. */
    unsigned n    = ++guessers[i].wrong;
    uint64_t wait = 0;
    if (n > FREE_GUESSES) {
        wait = n - FREE_GUESSES > 6 ? WAIT_MAX_MS : (uint64_t)1000 << (n - FREE_GUESSES - 1);
    }
    guessers[i].next = now + wait;
}

/**
 * Checks whether a guess has to wait.
 * @param who  the address that it comes from
 * @param now  the time
 * @return     nonzero if so
 */
static int must_wait(const char *who, uint64_t now) {
    size_t i = find_guesser(who);
    if (now - window_start > WINDOW_MS) {
        window_start   = now;
        window_guesses = 0;
    }
    return window_guesses >= WINDOW_MAX || (strcmp(guessers[i].who, who) == 0 && now < guessers[i].next);
}

/**
 * Finds a place for a login: a free one, or else that of the login that has
 * not been used for longest.
 * @return  its index
 */
static size_t find_place(void) {
    size_t oldest = 0;
    for (size_t i = 0; i < LOGINS_MAX; i++) {
        if (!logins[i].token[0]) {
            return i;
        }
        if (logins[i].used < logins[oldest].used) {
            oldest = i;
        }
    }
    return oldest;
}

/**
 * Logs someone in, if they know the password.
 * @param who    the address they are at
 * @param typed  the password they gave
 * @param now    the time
 * @param token  set to what shows from now on that they are logged in
 * @return       an at_lock_result
 */
int at_lock_open(const char *who, const char *typed, uint64_t now, char token[AT_TOKEN_LEN + 1]) {
    if (!password[0]) {
        return AT_LOCK_NONE;
    }
    if (must_wait(who, now)) {
        return AT_LOCK_WAIT;
    }
    window_guesses++;
    if (!at_password_check(password, typed)) {
        note_wrong(who, now);
        return AT_LOCK_WRONG;
    }

    /* They know the password: their wrong guesses are forgotten. */
    size_t guesser = find_guesser(who);
    if (strcmp(guessers[guesser].who, who) == 0) {
        memset(&guessers[guesser], 0, sizeof guessers[guesser]);
    }

    /* They get a random token, which logs them in from now on. */
    for (size_t i = 0; i < AT_TOKEN_LEN; i += 16) {
        snprintf(token + i, 17, "%016llx", (unsigned long long)at_random64());
    }
    size_t place = find_place();
    memcpy(logins[place].token, token, AT_TOKEN_LEN + 1);
    logins[place].used = now;
    return AT_LOCK_OPENED;
}

/* ---- being logged in ---- */

/**
 * Checks whether someone is logged in.
 * @param token  what they got when they logged in
 * @param now    the time
 * @return       nonzero if they are
 */
int at_lock_check(const char *token, uint64_t now) {
    if (strlen(token) != AT_TOKEN_LEN) {
        return 0;
    }

    /* Using a login keeps it from running out. */
    int found = 0;
    for (size_t i = 0; i < LOGINS_MAX; i++) {
        unsigned differs = 0; /* as with passwords: all of it is looked at */
        for (size_t k = 0; k < AT_TOKEN_LEN; k++) {
            differs |= (unsigned char)(logins[i].token[k] ^ token[k]);
        }
        if (!differs && now - logins[i].used < AT_LOGIN_LASTS) {
            logins[i].used = now;
            found          = 1;
        }
    }

    return found;
}

/**
 * Logs someone out.
 * @param token  what they got when they logged in
 */
void at_lock_close(const char *token) {
    for (size_t i = 0; i < LOGINS_MAX; i++) {
        if (strcmp(logins[i].token, token) != 0) {
            continue;
        }
        memset(&logins[i], 0, sizeof logins[i]);
    }
}
