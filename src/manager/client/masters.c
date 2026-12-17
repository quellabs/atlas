#include "manager/client/masters.h"

#include "core/util.h"
#include "web/httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define PATH       "/api/v1/masters"
#define ANSWER_MAX 8192u
#define CANDIDATES (AT_MAX_MASTERS + 2)

struct at_masters_query {
    at_httpc      *conn;
    at_masters_fn *done;
    void          *ctx;
    int            status; /* HTTP */
    at_buf         answer;
};

/* ---- which master to try ---- */

/**
 * Adds an address to the ones to try, unless it is there already.
 * @param all   the addresses
 * @param n     how many there are
 * @param addr  the address, or "" for none
 */
static void add_candidate(const char **all, size_t *n, const char *addr) {
    if (!*addr) {
        return;
    }
    for (size_t i = 0; i < *n; i++) {
        if (strcmp(all[i], addr) == 0) {
            return;
        }
    }
    all[(*n)++] = addr;
}

/**
 * Picks the master to try: the leader it was with last, then the address it
 * was given, then the others it was told of, and round again.
 * @param known   what the manager keeps, with the masters it was told of
 * @param given   the address it was given
 * @param leader  the leader it was with last, or ""
 * @param turn    how many it has tried since it was last subscribed
 * @return        the address
 */
const char *at_masters_pick(const at_identity *known, const char *given, const char *leader, size_t turn) {
    const char *all[CANDIDATES];
    size_t      n = 0;
    add_candidate(all, &n, leader);
    add_candidate(all, &n, given);
    for (size_t i = 0; i < known->nmasters; i++) {
        add_candidate(all, &n, known->masters[i]);
    }
    return n ? all[turn % n] : given;
}

/* ---- asking a master ---- */

/**
 * Tells the owner what came, and forgets the query.
 * @param q  the query
 */
static void finish(at_masters_query *q) {
    at_master_addr *masters = at_xcalloc(AT_MAX_MASTERS, sizeof *masters);
    size_t          n       = 0, i, max;
    yyjson_val     *item;
    yyjson_doc     *doc  = q->status == 200 ? yyjson_read((const char *)q->answer.data, q->answer.len, 0) : NULL;
    yyjson_val     *list = yyjson_obj_get(yyjson_doc_get_root(doc), "masters");

    /* All of them must be addresses, or none counts. */
    yyjson_arr_foreach(list, i, max, item) {
        const char *s = yyjson_get_str(item);
        if (n == AT_MAX_MASTERS || !s || !*s || strlen(s) > AT_ADDR_MAX) {
            n = 0;
            break;
        }
        snprintf(masters[n++], sizeof masters[0], "%s", s);
    }
    yyjson_doc_free(doc);

    q->done(q->ctx, masters, n);
    free(masters);
    at_masters_cancel(q);
}

/**
 * Called when the answer begins.
 * @param c         the connection
 * @param status    the HTTP status
 * @param location  not used
 * @param ctx       the query
 */
static void on_head(at_httpc *c, int status, const char *location, void *ctx) {
    at_masters_query *q = ctx;
    (void)c;
    (void)location;
    q->status = status;
}

/**
 * Called with part of the answer.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   the query
 */
static void on_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    at_masters_query *q = ctx;
    (void)c;
    if (q->answer.len + n <= ANSWER_MAX) {
        at_buf_add(&q->answer, data, n);
    }
}

/**
 * Called when the answer is complete.
 * @param c    the connection
 * @param ctx  the query
 */
static void on_end(at_httpc *c, void *ctx) {
    (void)c;
    finish(ctx);
}

/**
 * Called when the connection is gone before the answer was complete.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  the query
 */
static void on_gone(at_httpc *c, const char *why, void *ctx) {
    at_masters_query *q = ctx;
    (void)c;
    (void)why;
    q->conn   = NULL;
    q->status = 0;
    finish(q);
}

/**
 * Asks a master for the API addresses of all masters.
 * @param loop  the loop
 * @param tls   the manager's certificates, or NULL
 * @param addr  the master's API address
 * @param done  called with what it says
 * @param ctx   passed to it
 * @return      the query, or NULL if the address is not valid
 */
at_masters_query *at_masters_ask(uv_loop_t *loop, at_tls *tls, const char *addr, at_masters_fn *done, void *ctx) {
    static const at_httpc_handlers handlers = { on_head, on_body, on_end, on_gone };
    at_masters_query              *q        = at_xcalloc(1, sizeof *q);
    q->done                                 = done;
    q->ctx                                  = ctx;

    q->conn = at_httpc_open(loop, addr, tls, &handlers, q);
    if (!q->conn) {
        free(q);
        return NULL;
    }
    at_httpc_send(q->conn, "GET", PATH, "", NULL, 0);
    return q;
}

/**
 * Forgets a query, without telling its owner.
 * @param q  the query, or NULL
 */
void at_masters_cancel(at_masters_query *q) {
    if (!q) {
        return;
    }
    if (q->conn) {
        at_httpc_close(q->conn);
    }
    at_buf_free(&q->answer);
    free(q);
}
