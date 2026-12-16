#include "master/api/output.h"

#include "core/util.h"
#include "master/api/admin.h"
#include "master/master.h"
#include "master/peers/peers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define LINES   500  /* as on the supervisor's page */
#define WAIT_MS 8000 /* less than a follower waits for us */
#define MAX     16   /* requests that wait at the same time */
#define JSON    "application/json"

/* A request that waits for the worker's answer. */
typedef struct output {
    struct output   *next;
    at_http_request *r; /* NULL once the browser has gone */
    uint64_t         nonce;
    char             node[AT_ID_MAX + 1]; /* the only one whose answer counts */
    uv_timer_t       timer;
} output;

static output *waiting;
static size_t  nwaiting;

/**
 * Frees a request, once its timer is closed.
 * @param h  the timer
 */
static void on_timer_closed(uv_handle_t *h) {
    free(h->data);
}

/**
 * Forgets a request.
 * @param o  the request
 */
static void forget(output *o) {
    for (output **at = &waiting; *at; at = &(*at)->next) {
        if (*at == o) {
            *at = o->next;
            nwaiting--;
            break;
        }
    }
    uv_close((uv_handle_t *)&o->timer, on_timer_closed);
}

/**
 * Called when the worker has taken too long.
 * @param timer  the request's timer
 */
static void on_timeout(uv_timer_t *timer) {
    output *o = timer->data;
    at_admin_error(o->r, 504, "worker_slow", "the task's node did not send its output in time; try again", NULL);
    o->r = NULL;
    forget(o);
}

/**
 * Starts waiting for a worker's answer.
 * @param r     the request
 * @param node  the task's node
 * @return      the request that waits
 */
static output *wait_for(at_http_request *r, const char *node) {
    output *o = at_xcalloc(1, sizeof *o);
    o->r      = r;
    o->nonce  = at_peers_nonce();
    snprintf(o->node, sizeof o->node, "%s", node);
    o->next = waiting;
    waiting = o;
    nwaiting++;

    uv_timer_init(at_net_loop(at_master_net()), &o->timer);
    o->timer.data = o;
    uv_timer_start(&o->timer, on_timeout, WAIT_MS, 0);
    return o;
}

/**
 * Asks the task's worker for its last lines, and answers the page when they
 * come: {"output": the lines}.
 * @param r     the request
 * @param task  the task
 */
void at_output_ask(at_http_request *r, const at_task_ref *task) {
    const at_cluster_task *t      = at_cluster_find_task(at_master_cluster(), task->owner, task->id);
    const at_link         *worker = t ? at_peers_worker(t->node->id) : NULL;
    if (!t) {
        at_admin_error(r, 404, "not_found", "there is no such task", NULL);
        return;
    }
    if (!worker) {
        at_admin_error(r, 503, "node_away", "its node is not connected", NULL);
        return;
    }

    if (nwaiting == MAX) {
        at_admin_error(r, 429, "too_many", "too many wait for output; try again in a moment", NULL);
        return;
    }

    /* The worker answers to the nonce, as it does for atlas logs. */
    const output  *o = wait_for(r, t->node->id);
    at_log_request m = { *task, LINES };
    at_buf         b = { 0 };
    if (at_encode_log_request(&b, &m) == AT_OK) {
        at_peer_send(worker->peer, AT_MSG_LOGS, o->nonce, &b);
    }
    at_buf_free(&b);
}

/**
 * Answers the page with what a worker sent, or why it could not.
 * @param r  the request
 * @param m  the worker's answer
 */
static void answer(at_http_request *r, const at_log_lines *m) {
    if (!m->ok) {
        char why[300];
        snprintf(why, sizeof why, "%.*s", (int)m->len, (const char *)m->data);
        at_admin_error(r, 502, "no_output", why, NULL);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o   = yyjson_mut_obj(doc);
    size_t          len;
    yyjson_mut_doc_set_root(doc, o);
    yyjson_mut_obj_add_strn(doc, o, "output", (const char *)m->data, m->len);
    char *json = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, &len);
    yyjson_mut_doc_free(doc);

    at_http_answer(r, 200, JSON, AT_HTTP_BROWSER, json ? json : "{}", json ? len : 2);
    free(json);
}

/**
 * Hands the page a worker's answer, if the page asked for it.
 * @param nonce  what the worker answers to
 * @param node   the worker's node
 * @param m      its answer
 * @return       nonzero if it was for the page
 */
int at_output_got(uint64_t nonce, const char *node, const at_log_lines *m) {
    for (output *o = waiting; o; o = o->next) {
        if (o->nonce != nonce || strcmp(o->node, node) != 0) {
            continue;
        }

        if (o->r) {
            answer(o->r, m);
        }
        o->r = NULL;
        forget(o);
        return 1;
    }
    return 0;
}

/**
 * Forgets a request whose browser has gone.
 * @param r  the request
 */
void at_output_gone(const at_http_request *r) {
    for (output *o = waiting; o; o = o->next) {
        if (o->r != r) {
            continue;
        }
        o->r = NULL;
        forget(o);
        return;
    }
}

/**
 * Forgets every request, as the master stops.
 */
void at_output_stop(void) {
    while (waiting) {
        waiting->r = NULL;
        forget(waiting);
    }
}
