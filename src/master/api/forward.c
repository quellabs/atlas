#include "master/api/forward.h"

#include "core/util.h"
#include "master/api/admin.h"
#include "master/master.h"
#include "web/httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAIT_MS 10000 /* how long the leader may take to answer */
#define TRIES   3     /* the leader that we know, and the ones that leadership passes to meanwhile */
#define JSON    "application/json"

/* A request that waits for the leader's answer. */
typedef struct forward {
    struct forward  *next;
    at_http_request *r; /* what the browser asked; NULL once it has gone */
    at_httpc        *c; /* the connection to the leader, or NULL */
    uv_timer_t       timer;
    char             header[AT_HTTP_ADMIN_MAX + 32]; /* Atlas-Admin */
    char             tried[AT_ADDR_MAX + 1];         /* where it went last */
    int              tries, status;
    char             where[AT_ADDR_MAX + 1]; /* where a redirect leads */
    at_buf           answer;
} forward;

static forward *waiting;

/* ---- ending ---- */

/**
 * Frees a request that has been answered, once its timer is closed.
 * @param h  the timer
 */
static void on_timer_closed(uv_handle_t *h) {
    forward *f = h->data;
    at_buf_free(&f->answer);
    free(f);
}

/**
 * Forgets a request, and closes its connection to the leader.
 * @param f  the request
 */
static void forget(forward *f) {
    for (forward **at = &waiting; *at; at = &(*at)->next) {
        if (*at == f) {
            *at = f->next;
            break;
        }
    }
    if (f->c) {
        at_httpc_close(f->c);
    }
    uv_close((uv_handle_t *)&f->timer, on_timer_closed);
}

/**
 * Answers the browser with what the leader answered, and forgets the request.
 * @param f  the request
 */
static void answer(forward *f) {
    if (f->r) {
        at_http_answer(f->r, f->status, JSON, AT_HTTP_BROWSER, f->answer.data, f->answer.len);
    }
    forget(f);
}

/**
 * Answers the browser with an error, and forgets the request.
 * @param f        the request
 * @param status   the HTTP status
 * @param code     why, in a word
 * @param message  for people
 */
static void fail(forward *f, int status, const char *code, const char *message) {
    if (f->r) {
        at_admin_error(f->r, status, code, message, NULL);
    }
    forget(f);
}

/* ---- the leader ---- */

static void try_at(forward *f, const char *addr);

/**
 * Called when the leader's answer begins.
 * @param c         the connection
 * @param status    its HTTP status
 * @param location  where a redirect leads, or ""
 * @param ctx       the request
 */
static void on_head(at_httpc *c, int status, const char *location, void *ctx) {
    forward *f = ctx;
    (void)c;
    f->status   = status;
    f->where[0] = '\0';
    if (status == 307) {
        at_httpc_where(location, f->where, sizeof f->where);
    }
    f->answer.len = 0;
}

/**
 * Called with part of the leader's answer.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   the request
 */
static void on_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    forward *f = ctx;
    (void)c;
    at_buf_add(&f->answer, data, n);
}

/**
 * Called when the leader has answered. One that has just stopped leading
 * names the new leader, and the request goes there: stopping a task twice
 * changes nothing.
 * @param c    the connection
 * @param ctx  the request
 */
static void on_end(at_httpc *c, void *ctx) {
    forward *f = ctx;
    at_httpc_close(c);
    f->c = NULL;

    if (f->status == 307 && f->where[0] && f->tries < TRIES) {
        try_at(f, f->where);
        return;
    }
    if (f->status == 307) {
        fail(f, 503, "no_leader", "leadership is changing; try again in a moment");
        return;
    }
    answer(f);
}

/**
 * Called when the connection to the leader has failed before it answered.
 * If another master leads by now, the request goes there.
 * @param c    the connection, which has closed itself
 * @param why  what went wrong
 * @param ctx  the request
 */
static void on_gone(at_httpc *c, const char *why, void *ctx) {
    forward    *f      = ctx;
    const char *leader = at_replica_leader_api(at_master_replica());
    char        message[300];
    (void)c;
    f->c = NULL;

    if (leader && strcmp(leader, f->tried) != 0 && f->tries < TRIES) {
        try_at(f, leader);
        return;
    }
    snprintf(message, sizeof message, "the leader, at %s, cannot be reached: %s", f->tried, why);
    fail(f, 502, "leader_unreachable", message);
}

/**
 * Sends the request to a master that leads, as far as we know.
 * @param f     the request
 * @param addr  its API address
 */
static void try_at(forward *f, const char *addr) {
    static const at_httpc_handlers handlers = { on_head, on_body, on_end, on_gone };
    const at_http_request         *r        = f->r;
    snprintf(f->tried, sizeof f->tried, "%s", addr);
    f->tries++;

    f->c = at_httpc_open(at_net_loop(at_master_net()), addr, at_net_tls(at_master_net()), &handlers, f);
    if (!f->c) {
        fail(f, 502, "leader_unreachable", "the leader's address is not valid");
        return;
    }
    at_httpc_send(f->c, r->method, r->url, f->header, r->body ? r->body : "", r->body ? r->len : 0);
}

/**
 * Called when the leader has taken too long. Whether it has done what was
 * asked, the page sees in the state that it asks for next.
 * @param timer  the request's timer
 */
static void on_timeout(uv_timer_t *timer) {
    fail(timer->data, 504, "leader_slow", "the leader did not answer in time; try again");
}

/* ---- requests ---- */

/**
 * Passes a request of the page on to the leader, and answers with what the
 * leader answers.
 * @param r      the request
 * @param admin  the admin's certificate in hex; or "local" without TLS
 */
void at_forward(at_http_request *r, const char *admin) {
    const char *leader = at_replica_leader_api(at_master_replica());
    if (!leader) {
        at_admin_error(r, 503, "no_leader", "no master leads at the moment; try again", NULL);
        return;
    }

    forward *f = at_xcalloc(1, sizeof *f);
    f->r       = r;
    f->next    = waiting;
    waiting    = f;
    snprintf(f->header, sizeof f->header, "Atlas-Admin: %s\r\n", admin);

    uv_timer_init(at_net_loop(at_master_net()), &f->timer);
    f->timer.data = f;
    uv_timer_start(&f->timer, on_timeout, WAIT_MS, 0);
    try_at(f, leader);
}

/**
 * Forgets a request whose browser has gone.
 * @param r  the request
 */
void at_forward_gone(const at_http_request *r) {
    for (forward *f = waiting; f; f = f->next) {
        if (f->r != r) {
            continue;
        }
        f->r = NULL;
        forget(f);
        return;
    }
}

/**
 * Forgets every request, as the master stops.
 */
void at_forward_stop(void) {
    while (waiting) {
        waiting->r = NULL;
        forget(waiting);
    }
}
