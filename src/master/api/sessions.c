#include "master/api/sessions.h"

#include "core/util.h"
#include "master/api/admin.h"
#include "master/master.h"
#include "master/security/accounts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define COOKIE     "atlas_session"
#define TOKEN      32 /* random bytes of a session's key */
#define SESSIONS   256
#define LIFE_S     43200u /* twelve hours */
#define ROUNDS     4000u  /* of a password check at a time: a few milliseconds */
#define WAITING    16     /* logins that wait to be checked */
#define PLACES     1024   /* addresses that gave wrong passwords, which are remembered */
#define FREE_TRIES 3      /* wrong passwords before an address has to wait */
#define WAIT_MAX_S 900u
#define JSON       "application/json"

/* Someone who has logged in. */
typedef struct {
    char     token[2 * TOKEN + 1]; /* the key in the cookie, in hex; "" if the slot is free */
    char     account[AT_ID_MAX + 1];
    char     hash[AT_PASSWORD_HASH]; /* the scrambled password it logged in with: a new one ends it */
    uint64_t until;                  /* when it ends, by the event loop's clock */
} session;

/* An address that tried to log in without a right password. */
typedef struct {
    char     from[64];
    unsigned wrong; /* how many tries, one after the other, none of them right */
    uint64_t until; /* before then, it may not try again */
    uint64_t last;  /* when it last tried */
} place;

/* A login that waits for its password to be checked. */
typedef struct login {
    struct login      *next;
    at_http_request   *r;
    char               account[AT_ID_MAX + 1];
    char               hash[AT_PASSWORD_HASH]; /* what it is checked against: the account's, or a decoy */
    at_password_check *check;
} login;

static session    sessions[SESSIONS];
static place      places[PLACES];
static login     *logins; /* the first is being checked */
static uv_timer_t stepper;
static int        has_stepper;

/* ---- helpers ---- */

/**
 * Tells the time of the event loop.
 * @return  milliseconds
 */
static uint64_t now_ms(void) {
    return uv_now(at_net_loop(at_master_net()));
}

/**
 * Compares two texts in a time that does not tell where they differ.
 * @param a  one
 * @param b  the other, as long
 * @param n  their length
 * @return   nonzero if they are the same
 */
static int same_secret(const char *a, const char *b, size_t n) {
    unsigned differs = 0;
    for (size_t i = 0; i < n; i++) {
        differs |= (unsigned)(a[i] ^ b[i]);
    }
    return !differs;
}

/**
 * Finds the key of the session in a request's cookies.
 * @param r    the request
 * @param out  set to the key
 * @return     nonzero if there is one
 */
static int token_of(const at_http_request *r, char out[2 * TOKEN + 1]) {
    const char *at = r->cookie;
    while ((at = strstr(at, COOKIE "=")) != NULL) {
        /* Only the whole name of a cookie counts, with a key of the right length. */
        int first = at == r->cookie || at[-1] == ' ' || at[-1] == ';';
        at += strlen(COOKIE "=");
        size_t len = strcspn(at, "; ");
        if (!first || len != 2 * TOKEN || strspn(at, "0123456789abcdef") < len) {
            continue;
        }

        memcpy(out, at, len);
        out[len] = '\0';
        return 1;
    }
    return 0;
}

/* ---- sessions ---- */

/**
 * Finds the session of a request.
 * @param r  the request
 * @return   the session, or NULL if it has none, or none that is valid
 */
static session *find_session(const at_http_request *r) {
    char token[2 * TOKEN + 1];
    if (!token_of(r, token)) {
        return NULL;
    }

    /* Every slot is compared, so that the time does not tell which. */
    session *found = NULL;
    for (size_t i = 0; i < SESSIONS; i++) {
        int same = same_secret(sessions[i].token, token, 2 * TOKEN);
        found    = sessions[i].token[0] && same ? &sessions[i] : found;
    }

    /* One that has ended is forgotten. */
    if (found && found->until <= now_ms()) {
        memset(found, 0, sizeof *found);
        return NULL;
    }
    return found;
}

/**
 * Tells which account a request comes from: one with a valid session, whose
 * account is still there with the same password. A session whose account has
 * been removed, or has a new password, ends.
 * @param r    the request
 * @param out  set to the account
 * @return     nonzero if there is one
 */
int at_sessions_account(const at_http_request *r, char out[64]) {
    char     hash[AT_PASSWORD_HASH];
    session *s = find_session(r);
    if (!s) {
        return 0;
    }
    if (!at_accounts_hash(s->account, hash) || strcmp(hash, s->hash) != 0) {
        memset(s, 0, sizeof *s);
        return 0;
    }

    snprintf(out, 64, "%s", s->account);
    return 1;
}

/**
 * Starts a session: in a free slot, or else in place of the one that ends
 * first.
 * @param account  who has logged in
 * @param hash     the scrambled password that they logged in with
 * @return         the session, or NULL if no key can be made
 */
static session *start_session(const char *account, const char *hash) {
    uint8_t  key[TOKEN];
    session *s = &sessions[0];
    for (size_t i = 0; i < SESSIONS && s->token[0]; i++) {
        int better = !sessions[i].token[0] || sessions[i].until < s->until;
        s          = better ? &sessions[i] : s;
    }

    if (uv_random(NULL, NULL, key, sizeof key, 0, NULL) != 0) {
        return NULL;
    }
    at_to_hex(s->token, key, sizeof key);
    snprintf(s->account, sizeof s->account, "%s", account);
    snprintf(s->hash, sizeof s->hash, "%s", hash);
    s->until = now_ms() + LIFE_S * 1000u;
    return s;
}

/* ---- addresses that give wrong passwords ---- */

/**
 * Finds what is remembered of an address.
 * @param from  the address
 * @param add   whether to make room for it if there is none: in place of
 *              the one that tried longest ago
 * @return      what is remembered, or NULL
 */
static place *find_place(const char *from, int add) {
    place *oldest = &places[0];
    for (size_t i = 0; i < PLACES; i++) {
        if (places[i].from[0] && strcmp(places[i].from, from) == 0) {
            return &places[i];
        }
        if (places[i].last < oldest->last) {
            oldest = &places[i];
        }
    }
    if (!add) {
        return NULL;
    }

    memset(oldest, 0, sizeof *oldest);
    snprintf(oldest->from, sizeof oldest->from, "%s", from);
    return oldest;
}

/**
 * Notes a try from an address, which counts as a wrong password until it
 * turns out right: after a few, it waits before it may try again, twice as
 * long each time. It counts before it is checked, so that the tries that
 * wait in line count too.
 * @param from  the address
 */
static void note_try(const char *from) {
    place *p = find_place(from, 1);
    p->last  = now_ms();
    p->wrong++;
    if (p->wrong <= FREE_TRIES) {
        return;
    }

    unsigned times = p->wrong - FREE_TRIES - 1;
    uint64_t wait  = times >= 10 ? WAIT_MAX_S : 1u << times;
    p->until       = p->last + (wait < WAIT_MAX_S ? wait : WAIT_MAX_S) * 1000u;
}

/* ---- checking passwords ---- */

static void on_step(uv_timer_t *timer);

/**
 * Takes the first login from the line, and goes on with the next.
 */
static void next_login(void) {
    login *l = logins;
    logins   = l->next;
    at_password_check_free(l->check);
    free(l);
    if (logins) {
        uv_timer_start(&stepper, on_step, 0, 0);
    }
}

/**
 * Answers a login whose password has been checked.
 * @param l      the login
 * @param right  whether the password was right
 */
static void answer_login(login *l, int right) {
    char hash[AT_PASSWORD_HASH], body[128], headers[256];

    /* Right for the password the account has now: it may have been removed, or
     * set anew, while this was checked. A decoy is never an account's. */
    if (!right || !at_accounts_hash(l->account, hash) || strcmp(hash, l->hash) != 0) {
        at_admin_error(l->r, 401, "wrong", "That name and password are not right.", NULL);
        return;
    }
    const session *s = start_session(l->account, l->hash);
    if (!s) {
        at_admin_error(l->r, 500, "internal", "no key could be made for the session", NULL);
        return;
    }

    place *p = find_place(l->r->from, 0);
    if (p) {
        memset(p, 0, sizeof *p);
    }
    snprintf(headers, sizeof headers, "Set-Cookie: " COOKIE "=%s; Path=/; Max-Age=%u; Secure; HttpOnly; SameSite=Strict\r\n", s->token, LIFE_S);
    int n = snprintf(body, sizeof body, "{\"account\":\"%s\"}", s->account);
    at_http_answer(l->r, 200, JSON, headers, body, (size_t)n);
}

/**
 * Takes a step in checking the first login's password, and answers it once
 * that is done.
 * @param timer  the timer
 */
static void on_step(uv_timer_t *timer) {
    login *l = logins;
    if (!l) {
        return;
    }

    int right = at_password_check_step(l->check, ROUNDS);
    if (right < 0) {
        uv_timer_start(timer, on_step, 0, 0);
        return;
    }
    answer_login(l, right);
    next_login();
}

/**
 * Puts a login in line to be checked.
 * @param r         the request
 * @param account   the name that was given
 * @param password  the password that was given
 */
static void queue_login(at_http_request *r, const char *account, const char *password) {
    login *l = at_xcalloc(1, sizeof *l);
    l->r     = r;
    if (!at_id_valid(account) || !at_accounts_hash(account, l->hash)) {
        at_password_decoy(l->hash);
    }
    snprintf(l->account, sizeof l->account, "%s", account);
    l->check = at_password_check_start(l->hash, password);
    note_try(r->from);

    /* At the end of the line. */
    login **end = &logins;
    while (*end) {
        end = &(*end)->next;
    }
    *end = l;

    /* The first in line is checked at once. */
    if (!has_stepper) {
        uv_timer_init(at_net_loop(at_master_net()), &stepper);
        has_stepper = 1;
    }
    if (logins == l) {
        uv_timer_start(&stepper, on_step, 0, 0);
    }
}

/**
 * Tells how many logins wait.
 * @return  the number
 */
static size_t waiting(void) {
    size_t n = 0;
    for (const login *l = logins; l; l = l->next) {
        n++;
    }
    return n;
}

/**
 * Tells whether an address must wait before it may try again.
 * @param from  the address
 * @param out   set to how many seconds
 * @return      nonzero if it must
 */
static int must_wait(const char *from, uint64_t *out) {
    const place *p   = find_place(from, 0);
    uint64_t     now = now_ms();
    if (!p || p->until <= now) {
        return 0;
    }
    *out = (p->until - now + 999) / 1000;
    return 1;
}

/**
 * Refuses a login, if it has to wait: because wrong passwords came from its
 * address, or because too many others wait already.
 * @param r  the request
 * @return   nonzero if it has been refused
 */
static int refused(at_http_request *r) {
    uint64_t wait;
    if (must_wait(r->from, &wait)) {
        char why[128];
        snprintf(why, sizeof why, "Too many wrong passwords came from here. Try again in %llu second%s.", (unsigned long long)wait, wait == 1 ? "" : "s");
        at_admin_error(r, 429, "wait", why, NULL);
        return 1;
    }

    if (waiting() >= WAITING) {
        at_admin_error(r, 429, "busy", "Too many people log in at once. Try again in a moment.", NULL);
        return 1;
    }
    return 0;
}

/**
 * Handles a login: {"name", "password"}. It is answered once the password
 * has been checked, with a cookie for the session if it was right.
 * @param r  the request
 */
void at_sessions_login(at_http_request *r) {
    yyjson_doc *doc      = r->body ? yyjson_read(r->body, r->len, 0) : NULL;
    yyjson_val *root     = yyjson_doc_get_root(doc);
    const char *account  = yyjson_get_str(yyjson_obj_get(root, "name"));
    const char *password = yyjson_get_str(yyjson_obj_get(root, "password"));

    /* The password is kept nowhere else: what was read of it is freed below. */
    if (r->body) {
        memset(r->body, 0, r->len);
    }

    if (!account || !password) {
        at_admin_error(r, 400, "invalid", "a login has a \"name\" and a \"password\"", NULL);
    } else if (!refused(r)) {
        queue_login(r, account, password);
    }
    yyjson_doc_free(doc);
}

/**
 * Handles a logout: the session ends, and the browser forgets its cookie.
 * @param r  the request
 */
void at_sessions_logout(at_http_request *r) {
    session *s = find_session(r);
    if (s) {
        memset(s, 0, sizeof *s);
    }
    at_http_answer(r, 200, JSON, "Set-Cookie: " COOKIE "=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Strict\r\n", "{}", 2);
}

/**
 * Forgets a login whose browser has gone.
 * @param r  the request
 */
void at_sessions_gone(const at_http_request *r) {
    if (logins && logins->r == r) {
        uv_timer_stop(&stepper);
        next_login();
        return;
    }

    for (login **at = logins ? &logins->next : NULL; at && *at; at = &(*at)->next) {
        login *l = *at;
        if (l->r != r) {
            continue;
        }
        *at = l->next;
        at_password_check_free(l->check);
        free(l);
        return;
    }
}

/**
 * Forgets every session and login, as the master stops.
 */
void at_sessions_stop(void) {
    while (logins) {
        login *l = logins;
        logins   = l->next;
        at_password_check_free(l->check);
        free(l);
    }

    if (has_stepper) {
        uv_close((uv_handle_t *)&stepper, NULL);
        has_stepper = 0;
    }
    memset(sessions, 0, sizeof sessions);
}
