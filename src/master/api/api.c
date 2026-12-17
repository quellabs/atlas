#include "master/api/api.h"

#include "master/api/admin.h"
#include "master/api/documents.h"
#include "master/api/forward.h"
#include "master/api/lookup.h"
#include "master/api/output.h"
#include "core/util.h"
#include "manager/lines.h"
#include "master/api/calls.h"
#include "master/api/events.h"
#include "master/api/processes.h"
#include "master/api/stream.h"
#include "master/master.h"
#include "master/peers/watch.h"
#include "upgrade/register.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define API_PATH     "/api/v1/manager"
#define JSON         "application/json"
#define EVENTS       "application/x-ndjson" /* lines of JSON */
#define HEARTBEAT_MS 15000
#define REMOVED      "this master was removed from the cluster; the manager needs the address of another master"

static at_http       *server;
static int            secure; /* with TLS: managers are who their certificates say */
static int            stopping;
static at_api_stream *streams;
static uv_timer_t     heartbeat, reaper;

/* ---- answering ---- */

/**
 * Answers a request with an error. A redirect leads to the same path.
 * @param r        the request
 * @param status   the HTTP status
 * @param code     why, in a word
 * @param message  for people
 * @param where    the leader's API address, or that of another instance; or NULL
 */
void at_api_error(at_http_request *r, int status, const char *code, const char *message, const char *where) {
    char   location[AT_ADDR_MAX + sizeof r->url + 32] = "";
    at_buf b                                          = { 0 };
    if (status == 307) {
        snprintf(location, sizeof location, "Location: %s://%s%s\r\n", secure ? "https" : "http", where, r->url);
    }
    at_line_error(&b, code, message, where);
    at_http_answer(r, status, JSON, location, b.data, b.len);
    at_buf_free(&b);
}

/**
 * Refuses a request for a stream that is in HTTP/1.0, whose clients cannot
 * read the chunks that a stream is sent in. Other requests may be in HTTP/1.0.
 * @param r  the request
 * @return   nonzero if it was refused
 */
int at_api_refuse_old_http(at_http_request *r) {
    if (at_http_can_stream(r)) {
        return 0;
    }
    at_api_error(r, 505, "http_version", "a stream needs HTTP/1.1 or later", NULL);
    return 1;
}

/**
 * Sends a manager on to the leader, at its API address.
 * @param r  the request
 */
static void to_leader(at_http_request *r) {
    const char *leader = at_replica_leader_api(at_master_replica());
    if (!leader) {
        at_api_error(r, 503, "no_leader", "no master leads at the moment; try again", NULL);
        return;
    }
    at_api_error(r, 307, "not_leader", "this master is not the leader", leader);
}

/**
 * Adds an event to a stream. A stream that cannot take it has ended.
 * @param s  the stream
 * @param b  the event
 */
static void put(at_api_stream *s, const at_buf *b) {
    if (!s->r || !s->started || !b->len) {
        return;
    }
    at_http_send(s->r, b->data, b->len);
}

/* ---- streams ---- */

/**
 * Finds a stream by its request.
 * @param r  the request
 * @return   the stream, or NULL
 */
static at_api_stream *find_request(const at_http_request *r) {
    for (at_api_stream *s = streams; s; s = s->next) {
        if (s->r == r) {
            return s;
        }
    }
    return NULL;
}

/**
 * Finds a stream by its ID.
 * @param id  the ID, as a call names it
 * @return    the stream, or NULL
 */
static at_api_stream *find_stream(const char *id) {
    for (at_api_stream *s = streams; s; s = s->next) {
        if (s->r && strcmp(s->id, id) == 0) {
            return s;
        }
    }
    return NULL;
}

/**
 * Called when the reaper's time has come: forgets the streams that have ended.
 * Not at once, as that happens while the master goes through its links.
 * @param timer  the reaper
 */
static void on_reap(uv_timer_t *timer) {
    (void)timer;
    for (at_api_stream **at = &streams; *at;) {
        at_api_stream *s = *at;
        if (s->r) {
            at = &s->next;
            continue;
        }

        /* Its link goes with it. */
        *at = s->next;
        at_peers_api_closed(s->link);
        at_events_forget(s);
        free(s);
    }
}

/**
 * Marks a stream as ended: its link does not count any more, and it is
 * forgotten soon.
 * @param s  the stream
 */
static void end(at_api_stream *s) {
    s->r              = NULL;
    s->link->api.gone = 1;
    if (!stopping) {
        uv_timer_start(&reaper, on_reap, 0, 0);
    }
}

/**
 * Called when the connection of a request has gone: if it is a subscription,
 * its stream has ended; if it is a registration, its process is away; if the
 * leader or a worker was asked for it, its answer is not wanted.
 * @param r  the request
 */
static void on_gone(at_http_request *r) {
    at_forward_gone(r);
    at_output_gone(r);
    at_documents_gone(r);
    at_api_stream *s = at_processes_gone(r) ? NULL : find_request(r);
    if (s) {
        end(s);
    }
}

/**
 * Tells every stream and every registration that the master is still there.
 * @param timer  the timer
 */
static void on_heartbeat(uv_timer_t *timer) {
    (void)timer;
    at_buf b = { 0 };
    at_line_heartbeat(&b);
    for (at_api_stream *s = streams; s; s = s->next) {
        put(s, &b);
    }
    at_processes_send_all(&b);
    at_buf_free(&b);
}

/* ---- what the rest of the master does with a stream's link ---- */

/**
 * Lists the instances that the cluster's instance came from, from generation
 * 0 on, and itself last. Their statements were checked before this master
 * led the instance: a manager trusts this list rather than check them itself.
 * @param n  set to how many, one more than its generation
 * @return   the instances, to be freed
 */
static uint64_t *instance_history(size_t *n) {
    const at_chain *chain   = &at_master_cluster()->chain;
    uint64_t       *history = at_xcalloc(chain->n + 1, sizeof *history);
    history[0]              = chain->n ? chain->statements[0].previous : at_replica_members(at_master_replica())->cluster;
    for (uint32_t i = 0; i < chain->n; i++) {
        history[i + 1] = chain->statements[i].instance;
    }
    *n = chain->n + 1;
    return history;
}

/**
 * Lets a manager in: its events begin, with which instance of it it is and of
 * which instance of the cluster, and then all there is.
 * @param l      its link
 * @param epoch  the epoch that the masters agreed on
 * @return       nonzero if it is in; 0 if its connection has gone
 */
int at_api_accept(at_link *l, uint64_t epoch) {
    at_api_stream *s = l->api.stream;
    if (!s->r) {
        return 0;
    }

    size_t               n;
    uint64_t            *history = instance_history(&n);
    at_line_subscription m       = { s->id, l->api.id, epoch, at_net_cluster(at_master_net()), history[n - 1], n - 1, history, n };
    at_buf               b       = { 0 };
    at_line_subscribed(&b, &m);
    free(history);

    /* It is in before it is told so, as that may fail. */
    l->api.epoch = epoch;
    s->started   = 1;
    at_http_stream(s->r, EVENTS);
    put(s, &b);
    at_buf_free(&b);
    at_watch_start(l);
    return 1;
}

/**
 * Ends a stream whose events have begun, with an error that says why.
 * @param s        the stream
 * @param code     why, in a word
 * @param message  for people
 * @param where    the leader's API address, or that of another instance; or NULL
 */
static void last_event(at_api_stream *s, const char *code, const char *message, const char *where) {
    at_buf b = { 0 };
    at_line_error(&b, code, message, where);
    put(s, &b);
    at_buf_free(&b);

    /* Sending may have found the connection gone. */
    if (s->r) {
        at_http_end(s->r);
    }
}

/**
 * Tells in a word why a manager is refused, and the HTTP status for that.
 * @param code    an AT_REJECT_*
 * @param status  set to the status
 * @return        the word
 */
static const char *reject_word(int code, int *status) {
    *status = code == AT_REJECT_FENCED || code == AT_REJECT_BUSY || code == AT_REJECT_REPLACED ? 409 : 403;
    if (code == AT_REJECT_NOT_LEADER) {
        return "not_leader";
    }
    if (code == AT_REJECT_FENCED) {
        return "fenced";
    }
    if (code == AT_REJECT_REPLACED) {
        return "replaced";
    }
    return code == AT_REJECT_BUSY ? "busy" : "denied";
}

/**
 * Ends a stream, or refuses a subscription, of a master that was removed.
 * @param s  the stream
 */
static void removed(at_api_stream *s) {
    if (s->started) {
        last_event(s, "removed", REMOVED, NULL);
        return;
    }
    at_api_error(s->r, 410, "removed", REMOVED, NULL);
}

/**
 * Refuses a manager, or sends it away. Before its events have begun, that is
 * the answer; after, the last event. One that is sent to the leader goes to
 * the leader's API address.
 * @param l        its link
 * @param code     why, an AT_REJECT_*
 * @param where    for AT_REJECT_BUSY where the other instance is; or NULL
 * @param message  for people
 */
void at_api_reject(at_link *l, int code, const char *where, const char *message) {
    at_api_stream *s = l->api.stream;
    int            status;
    const char    *word = reject_word(code, &status);
    if (!s->r) {
        return;
    }
    if (code == AT_REJECT_NOT_LEADER) {
        where = at_replica_leader_api(at_master_replica());
    }

    /* A master that leads no more because it was removed says so. */
    if (code == AT_REJECT_NOT_LEADER && at_replica_removed(at_master_replica())) {
        removed(s);
    } else if (!s->started && code == AT_REJECT_NOT_LEADER) {
        to_leader(s->r);
    } else if (!s->started) {
        at_api_error(s->r, status, word, message, where);
    } else {
        last_event(s, word, message, where);
    }
    end(s);
}

/**
 * Sends a manager what the master would send a session, as an event.
 * @param l        its link
 * @param type     the message type
 * @param request  the request ID, which events do not need
 * @param b        the message
 */
void at_api_send(const at_link *l, uint16_t type, uint64_t request, const at_buf *b) {
    (void)request;
    at_buf out = { 0 };
    if (at_events_encode(&out, l->api.stream, type, b)) {
        put(l->api.stream, &out);
    }
    at_buf_free(&out);
}

/**
 * Tells where a manager connects from.
 * @param l     its link
 * @param out   set to the address, without a port; "" once it has gone
 * @param size  room in out
 */
void at_api_address(const at_link *l, char *out, size_t size) {
    const at_api_stream *s = l->api.stream;
    snprintf(out, size, "%s", s->r ? s->r->from : "");
}

/* ---- requests ---- */

/**
 * Checks who may ask anything. With TLS that is a manager whose certificate
 * has not been blocked; without, only this machine can connect.
 * @param r  the request
 * @return   NULL, or why not
 */
static const char *who_may_not(const at_http_request *r) {
    if (!secure) {
        return r->loopback ? NULL : "without TLS, only this machine may connect";
    }
    if (strcmp(r->role, "manager") != 0) {
        return "this takes the certificate of a manager";
    }
    return at_cluster_is_blocked(at_master_cluster(), r->id, r->made) ? "this certificate has been blocked" : NULL;
}

/**
 * Starts a subscription: the manager is let in as at_peers_hello does one that
 * uses a session, which may take the masters a moment. Until then the request
 * waits.
 * @param r        the request
 * @param id       the manager's ID
 * @param epoch    the epoch it holds, or 0 for a new instance
 * @param standby  whether it only stands by
 */
static void start_stream(at_http_request *r, const char *id, uint64_t epoch, int standby) {
    at_api_stream *s = at_xcalloc(1, sizeof *s);
    s->r             = r;
    s->next          = streams;
    streams          = s;
    snprintf(s->id, sizeof s->id, "%016llx%016llx", (unsigned long long)at_random64(), (unsigned long long)at_random64());

    s->link = at_peers_api_add(s, id, secure ? r->made : 0);
    at_peers_api_hello(s->link, epoch, standby);
}

/**
 * Handles a subscription: {"subscribe": {"id": ..., "epoch": ..., "standby": ...}}.
 * With TLS the ID is the certificate's, and need not be given.
 * @param r  the request
 * @param v  what follows "subscribe"
 */
static void subscribe(at_http_request *r, yyjson_val *v) {
    if (at_api_refuse_old_http(r)) {
        return;
    }

    yyjson_val *given = yyjson_obj_get(v, "id"), *epoch = yyjson_obj_get(v, "epoch"), *standby = yyjson_obj_get(v, "standby");
    const char *id = secure ? r->id : yyjson_get_str(given);
    if (!yyjson_is_obj(v) || (given && !yyjson_is_str(given)) || (epoch && !yyjson_is_uint(epoch)) || (standby && !yyjson_is_bool(standby))) {
        at_api_error(r, 400, "invalid", "subscribe takes an \"id\", an \"epoch\" and whether it is \"standby\"", NULL);
        return;
    }
    if (!id || !at_id_valid(id)) {
        at_api_error(r, 400, "invalid", "subscribe needs the manager's \"id\"", NULL);
        return;
    }

    if (secure && given && strcmp(yyjson_get_str(given), id) != 0) {
        at_api_error(r, 403, "denied", "that is not the ID of this certificate", NULL);
        return;
    }
    start_stream(r, id, epoch ? yyjson_get_uint(epoch) : 0, standby && yyjson_get_bool(standby));
}

/**
 * Handles a call, which names the stream that it belongs to.
 * @param r  the request
 */
static void call(at_http_request *r) {
    at_api_stream *s = find_stream(r->stream);
    at_call_answer a;
    if (!s || !s->started) {
        at_api_error(r, 404, "no_stream", r->stream[0] ? "there is no such stream here: subscribe again" : "a call names its stream, in Atlas-Stream-Id", NULL);
        return;
    }
    if (secure && strcmp(s->link->api.id, r->id) != 0) {
        at_api_error(r, 403, "denied", "that stream is of another manager", NULL);
        return;
    }

    at_calls_handle(s, r->body, r->len, &a);
    if (a.code) {
        at_api_error(r, a.status, a.code, a.message, NULL);
        return;
    }
    at_http_answer(r, 202, JSON, "", "{}", 2);
}

/**
 * Handles a request: a subscription, or a call; or one of a process that is
 * upgraded. Only the leader answers. The admins' page, and lookups, are handled apart.
 * @param r  the request
 */
static void on_request(at_http_request *r) {
    if (at_admin_request(r) || at_lookup_request(r, secure)) {
        return;
    }

    const char *why     = who_may_not(r);
    int         process = strcmp(r->url, AT_REGISTER_PATH) == 0;
    if ((strcmp(r->url, API_PATH) != 0 && !process) || strcmp(r->method, "POST") != 0) {
        at_api_error(r, 404, "not_found", "managers POST to " API_PATH, NULL);
        return;
    }
    if (why) {
        at_api_error(r, 403, "denied", why, NULL);
        return;
    }

    /* A process is upgraded with a program that the CA has signed, and is
     * known by its certificate. */
    if (process && !secure) {
        at_api_error(r, 403, "denied", "without TLS, nothing is upgraded", NULL);
        return;
    }

    /* One that was removed knows no leader any more, and sends nobody on
     * with what it last knew. */
    if (at_replica_removed(at_master_replica())) {
        at_api_error(r, 410, "removed", REMOVED, NULL);
        return;
    }

    /* Only the leader answers. */
    if (at_master_stopping()) {
        at_api_error(r, 503, "stopping", "this master is stopping", NULL);
        return;
    }
    if (!at_master_leading()) {
        to_leader(r);
        return;
    }

    /* A subscription has one key; anything else is a call. */
    yyjson_doc *doc   = r->body ? yyjson_read(r->body, r->len, 0) : NULL;
    yyjson_val *root  = yyjson_doc_get_root(doc);
    yyjson_val *start = yyjson_obj_size(root) == 1 ? yyjson_obj_get(root, "subscribe") : NULL;

    if (process) {
        at_processes_request(r, root);
    } else if (start) {
        subscribe(r, start);
    } else {
        call(r);
    }
    yyjson_doc_free(doc);
}

/* ---- starting and stopping ---- */

/**
 * Starts listening for managers. With TLS they need a certificate of the
 * cluster, as everyone else does.
 * @param addr  where to listen
 * @return      0 if that cannot be done
 */
int at_api_start(const char *addr) {
    static const at_http_handlers handlers = { on_request, on_gone, 0 };
    uv_loop_t                    *loop     = at_net_loop(at_master_net());
    const char                   *dir      = at_master_tls_dir();
    at_tls                       *tls      = NULL;
    char                          error[512];
    if (dir && !(tls = at_tls_load(dir, error, sizeof error))) {
        at_log("%s", error);
        return 0;
    }

    secure = tls != NULL;
    server = at_http_start(loop, addr, tls, &handlers);
    uv_timer_init(loop, &heartbeat);
    uv_timer_init(loop, &reaper);
    uv_timer_start(&heartbeat, on_heartbeat, HEARTBEAT_MS, HEARTBEAT_MS);
    return server != NULL;
}

/**
 * Stops listening, and ends every stream.
 */
void at_api_stop(void) {
    stopping = 1;
    at_forward_stop();
    at_output_stop();
    at_documents_stop();
    at_processes_stop();
    at_http_stop(server);
    uv_close((uv_handle_t *)&heartbeat, NULL);
    uv_close((uv_handle_t *)&reaper, NULL);
}
