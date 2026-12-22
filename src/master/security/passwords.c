#include "master/security/passwords.h"

#include "atlas/net.h"
#include "core/util.h"
#include "master/master.h"
#include "net/aws.h"
#include "net/tls.h"
#include "web/httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define RENEW_MS   (6 * 3600 * 1000ULL)  /* half of the twelve hours */
#define STALE_MS   (11 * 3600 * 1000ULL) /* if Amazon cannot be asked, one this old still works */
#define TIMEOUT_MS 30000
#define ANSWER_MAX 65536

/* Someone who waits for a password. */
typedef struct {
    at_passwords_done done;
    void             *ctx;
} waiter;

/* The password that a key got for a registry, and the asking for one. A
 * registry has more than one only if its key changed while Amazon was asked
 * with the one before. */
typedef struct entry {
    struct entry *next;
    char          registry[AT_REGISTRY_MAX + 1];
    char         *key_id, *secret; /* the key that it was asked with */
    char          username[AT_TEXT_MAX + 1];
    char         *password; /* or NULL */
    uint64_t      got;      /* when, in the loop's milliseconds */

    /* While Amazon is asked. */
    waiter          *waiters;
    size_t           nwaiters;
    int              asking;
    int              resolving; /* the address is being looked up */
    uv_getaddrinfo_t resolve;
    uv_timer_t       timer;
    int              timer_open;
    at_httpc        *conn;
    at_tls          *tls;
    char             host[AT_REGISTRY_MAX + 1];
    int              status;
    at_buf           answer;
} entry;

static entry *entries;

/**
 * Gives a password to everyone who waits for it, or tells them why there is
 * none; one that still works is given though asking failed.
 * @param e    the registry's entry
 * @param why  NULL if a password was got; else what went wrong
 */
static void answer_all(entry *e, const char *why) {
    uint64_t now   = uv_now(at_net_loop(at_master_net()));
    int      fresh = e->password && (!why || now - e->got < STALE_MS);
    at_login login = { e->registry, e->username, fresh ? e->password : "", AT_LOGIN_PASSWORD };
    waiter  *all   = e->waiters;
    size_t   n     = e->nwaiters;
    if (why) {
        at_log("cannot get a password for %s: %s", e->registry, why);
    }

    /* A callback may ask again: it starts on a clean entry. */
    e->waiters  = NULL;
    e->nwaiters = 0;
    for (size_t i = 0; i < n; i++) {
        all[i].done(fresh ? &login : NULL, fresh ? NULL : why, all[i].ctx);
    }
    free(all);
}

/**
 * Called once the timer is closed: asking is over.
 * @param h  the timer
 */
static void on_timer_closed(uv_handle_t *h) {
    entry *e      = h->data;
    e->timer_open = 0;
}

/**
 * Stops asking Amazon, and tells those who wait.
 * @param e    the registry's entry
 * @param why  NULL if a password was got; else what went wrong
 */
static void finish(entry *e, const char *why) {
    if (!e->asking) {
        return;
    }
    e->asking = 0;
    if (e->conn) {
        at_httpc_close(e->conn);
        e->conn = NULL;
    }

    at_tls_free(e->tls);
    e->tls = NULL;
    at_buf_free(&e->answer);

    uv_timer_stop(&e->timer);
    answer_all(e, why);
}

/**
 * Gives up when Amazon does not answer in time.
 * @param t  the timer
 */
static void on_timeout(uv_timer_t *t) {
    finish(t->data, "Amazon did not answer");
}

/**
 * Keeps how Amazon's answer begins.
 * @param c         the connection
 * @param status    the HTTP status
 * @param location  not used
 * @param ctx       the registry's entry
 */
static void on_head(at_httpc *c, int status, const char *location, void *ctx) {
    entry *e = ctx;
    (void)c;
    (void)location;
    e->status = status;
}

/**
 * Keeps part of Amazon's answer.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   the registry's entry
 */
static void on_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    entry *e = ctx;
    (void)c;
    if (e->answer.len + n <= ANSWER_MAX) {
        at_buf_add(&e->answer, data, n);
    }
}

/**
 * Reads the password in Amazon's whole answer.
 * @param c    the connection
 * @param ctx  the registry's entry
 */
static void on_end(at_httpc *c, void *ctx) {
    entry *e = ctx;
    char   password[AT_LOGIN_MAX + 1], why[512];
    (void)c;
    if (!at_aws_answer((const char *)e->answer.data, e->answer.len, e->username, sizeof e->username, password, sizeof password, why, sizeof why)) {
        finish(e, why);
        return;
    }

    free(e->password);
    e->password = at_xcalloc(1, strlen(password) + 1);
    strcpy(e->password, password);
    e->got = uv_now(at_net_loop(at_master_net()));
    finish(e, NULL);
}

/**
 * Called when the connection to Amazon failed.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  the registry's entry
 */
static void on_gone(at_httpc *c, const char *why, void *ctx) {
    entry *e = ctx;
    char   text[512];
    (void)c;
    e->conn = NULL;
    snprintf(text, sizeof text, "cannot reach %s: %s", e->host, why);
    finish(e, text);
}

/* What the connection to Amazon calls. */
static const at_httpc_handlers handlers = { on_head, on_body, on_end, on_gone };

/**
 * Writes the first address that a lookup found, with the port of HTTPS.
 * @param res   the addresses, or NULL
 * @param out   set to the address, such as "52.0.0.1:443"
 * @param size  room in out
 * @return      nonzero if there is one
 */
static int address_of(const struct addrinfo *res, char *out, size_t size) {
    char ip[64];
    if (!res) {
        return 0;
    }

    /* An IPv6 address is in brackets. */
    int v6 = res->ai_family == AF_INET6;
    int ok = (v6 ? uv_ip6_name((const struct sockaddr_in6 *)res->ai_addr, ip, sizeof ip) : uv_ip4_name((const struct sockaddr_in *)res->ai_addr, ip, sizeof ip)) == 0;
    snprintf(out, size, v6 ? "[%s]:443" : "%s:443", ok ? ip : "");
    return ok;
}

/**
 * Sends the signed request, once Amazon's address is known.
 * @param req     the lookup
 * @param status  0, or an error
 * @param res     the addresses
 */
static void on_resolved(uv_getaddrinfo_t *req, int status, struct addrinfo *res) {
    entry *e = req->data;
    char   addr[80];
    int    ok    = status == 0 && address_of(res, addr, sizeof addr);
    e->resolving = 0;
    uv_freeaddrinfo(res);
    if (!e->asking) {
        return;
    }

    char     headers[2048];
    at_login key = { e->registry, e->key_id, e->secret, AT_LOGIN_AWS };
    e->conn      = ok ? at_httpc_open_to(at_net_loop(at_master_net()), addr, e->host, e->tls, &handlers, e) : NULL;

    /* Signed now: the signature includes the time. */
    if (!e->conn || !at_aws_ask(&key, time(NULL), headers, sizeof headers)) {
        char why[512];
        snprintf(why, sizeof why, "cannot reach %s", e->host);
        finish(e, why);
        return;
    }
    at_httpc_send_as(e->conn, "POST", "/", AT_AWS_TYPE, headers, "{}", 2);
}

/**
 * Asks Amazon for a password: looks up the address of its API first.
 * @param e  the registry's entry
 */
static void ask(entry *e) {
    char       region[AT_REGISTRY_MAX + 1], why[512];
    uv_loop_t *loop = at_net_loop(at_master_net());

    /* First, as finish stops the timer, whatever goes wrong. */
    if (!e->timer_open) {
        uv_timer_init(loop, &e->timer);
        e->timer.data = e;
        e->timer_open = 1;
    }

    e->asking = 1;
    e->status = 0;
    e->tls    = at_tls_load_public(why, sizeof why);
    if (!e->tls || !at_aws_api(e->registry, region, e->host)) {
        finish(e, e->tls ? "it is not one of Amazon's registries" : why);
        return;
    }
    uv_timer_start(&e->timer, on_timeout, TIMEOUT_MS, 0);

    /* A lookup that was given up on may still be under way: it goes on. */
    struct addrinfo hints = { 0 };
    hints.ai_socktype     = SOCK_STREAM;
    e->resolve.data       = e;
    if (e->resolving) {
        return;
    }

    e->resolving = uv_getaddrinfo(loop, &e->resolve, on_resolved, e->host, "443", &hints) == 0;
    if (!e->resolving) {
        snprintf(why, sizeof why, "cannot look up %s", e->host);
        finish(e, why);
    }
}

/**
 * Finds the entry of a registry and a key. Without one, it is an entry of the
 * registry that can be given another key: one that is not asking, as what is
 * asked with a key belongs to that key.
 * @param key  the key
 * @return     the entry, or NULL if there is none
 */
static entry *find(const at_login *key) {
    entry *idle = NULL;
    for (entry *e = entries; e; e = e->next) {
        if (strcmp(e->registry, key->registry) != 0) {
            continue;
        }
        if (strcmp(e->key_id, key->username) == 0 && strcmp(e->secret, key->password) == 0) {
            return e;
        }
        idle = e->asking ? idle : e;
    }
    return idle;
}

/**
 * Finds the entry of a registry and a key, or makes one. An entry that gets
 * another key forgets its password.
 * @param key  the key
 * @return     the entry
 */
static entry *entry_of(const at_login *key) {
    entry *e = find(key);
    if (!e) {
        e = at_xcalloc(1, sizeof *e);
        snprintf(e->registry, sizeof e->registry, "%s", key->registry);
        e->next = entries;
        entries = e;
    }

    /* Another key: what the old one got may not be what this one may. */
    if (!e->key_id || strcmp(e->key_id, key->username) != 0 || strcmp(e->secret, key->password) != 0) {
        free(e->key_id);
        free(e->secret);
        free(e->password);
        e->key_id   = strcpy(at_xcalloc(1, strlen(key->username) + 1), key->username);
        e->secret   = strcpy(at_xcalloc(1, strlen(key->password) + 1), key->password);
        e->password = NULL;
    }
    return e;
}

/**
 * Gets a password with a key: the one we have, if it is fresh; else from
 * Amazon.
 * @param key   the key: an AT_LOGIN_AWS login
 * @param done  called with the password, now or later
 * @param ctx   passed to it
 */
void at_passwords_get(const at_login *key, at_passwords_done done, void *ctx) {
    entry   *e   = entry_of(key);
    uint64_t now = uv_now(at_net_loop(at_master_net()));
    if (e->password && now - e->got < RENEW_MS) {
        at_login login = { e->registry, e->username, e->password, AT_LOGIN_PASSWORD };
        done(&login, NULL, ctx);
        return;
    }

    e->waiters                = at_xrealloc(e->waiters, (e->nwaiters + 1) * sizeof *e->waiters);
    e->waiters[e->nwaiters++] = (waiter){ done, ctx };
    if (!e->asking) {
        ask(e);
    }
}

/**
 * Stops asking, and tells those who wait that there is no password. What is
 * under way ends while the loop closes; at_passwords_free comes after that.
 */
void at_passwords_stop(void) {
    for (entry *e = entries; e; e = e->next) {
        finish(e, "the master is stopping");
        if (e->resolving) {
            uv_cancel((uv_req_t *)&e->resolve);
        }
        if (e->timer_open) {
            uv_close((uv_handle_t *)&e->timer, on_timer_closed);
        }
    }
}

/**
 * Frees what is kept, once the loop has closed.
 */
void at_passwords_free(void) {
    while (entries) {
        entry *e = entries;
        entries  = e->next;
        free(e->key_id);
        free(e->secret);
        free(e->password);
        free(e);
    }
}
