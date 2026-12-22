#include "manager/client/upstream.h"

#include "core/util.h"
#include "manager/client/identity.h"
#include "manager/client/inbound.h"
#include "manager/client/masters.h"
#include "manager/client/outbound.h"
#include "web/httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define PATH           "/api/v1/manager"
#define SILENCE_MS     60000 /* nothing heard for this long: the master is gone. It beats every 15 s */
#define CONNECT_MS     15000 /* to be answered at all */
#define TICK_MS        5000
#define RETRY_MS       1000
#define MAX_RETRY_MS   5000
#define REDIRECTS      4                               /* in a row: more is a loop */
#define ATLAS_LINE_MAX (2u * AT_MAX_DOCUMENT + 65536u) /* an event, escaped */
#define ANSWER_MAX     65536u                          /* of an answer that is not a stream */
#define CALLS_MAX      1024                            /* that wait to be sent */
#define REFRESH_MS     600000                          /* how often it asks for the masters again */

struct at_upstream {
    uv_loop_t           *loop;
    at_tls              *tls;
    at_upstream_handlers h;
    void                *ctx;
    char                 master[AT_ADDR_MAX + 1]; /* where it enters the cluster */
    char                 target[AT_ADDR_MAX + 1]; /* where it was sent: the leader */
    char                 leader[AT_ADDR_MAX + 1]; /* the one it was subscribed at last, or "" */
    size_t               turn;                    /* masters tried since then */
    at_masters_query    *query;                   /* asking for the masters */
    char                 id[AT_ID_MAX + 1];
    int                  standby;
    const char          *identity_file;
    at_identity          identity;

    /* The subscription. */
    at_httpc *stream;
    int       status; /* HTTP, of its answer */
    int       redirects;
    int       subscribed;
    char      stream_id[48];
    uint64_t  epoch;
    at_buf    in;    /* what has come and is not handled yet */
    uint64_t  heard; /* when something last came, or it was asked */

    /* Calls, one at a time on a connection of their own. */
    at_httpc *calls;
    int       calling;
    int       call_status;
    at_buf    call_answer;
    at_buf   *queue;
    size_t    nqueue;

    int        waiting; /* another instance is active */
    char       other[64];
    char       complaint[256]; /* what went wrong last, so that it is told once */
    int        stopped;
    uint64_t   retry_ms;
    uv_timer_t tick, retry, refresh;
    int        handles;
};

static void open_stream(at_upstream *u);
static void pump(at_upstream *u);
static void ask_masters(at_upstream *u);

/* ---- going wrong ---- */

/**
 * Writes down what went wrong, unless that was the last thing.
 * @param u    the connection
 * @param why  what
 */
static void complain(at_upstream *u, const char *why) {
    if (strcmp(u->complaint, why) == 0) {
        return;
    }
    snprintf(u->complaint, sizeof u->complaint, "%s", why);
    at_log("%s", why);
}

/**
 * Called when it is time to try again: at the leader it was with, then at the
 * address it was given, then at the other masters, in turn. One that does not
 * lead sends it on.
 * @param timer  the timer
 */
static void on_retry(uv_timer_t *timer) {
    at_upstream *u = timer->data;
    if (u->stopped || u->stream) {
        return;
    }

    snprintf(u->target, sizeof u->target, "%s", at_masters_pick(&u->identity, u->master, u->leader, u->turn++));
    u->redirects = 0;
    open_stream(u);
}

/**
 * Forgets the calls, and their connection.
 * @param u  the connection
 */
static void drop_calls(at_upstream *u) {
    if (u->calls) {
        at_httpc_close(u->calls);
    }
    u->calls = NULL;
    for (size_t i = 0; i < u->nqueue; i++) {
        at_buf_free(&u->queue[i]);
    }
    u->nqueue  = 0;
    u->calling = 0;
}

/**
 * Ends the subscription, and starts again after a while, at another master
 * perhaps: the leader may be another one by then.
 * @param u    the connection
 * @param why  what happened
 */
static void drop(at_upstream *u, const char *why) {
    if (u->stream) {
        at_httpc_close(u->stream);
    }
    u->stream = NULL;
    drop_calls(u);
    at_buf_free(&u->in);

    /* The manager hears of it only if it was subscribed. */
    int was       = u->subscribed;
    u->subscribed = 0;
    if (was) {
        u->h.on_down(u, why, u->ctx);
    } else {
        complain(u, why);
    }

    if (!u->stopped) {
        uv_timer_start(&u->retry, on_retry, u->retry_ms, 0);
        u->retry_ms = u->retry_ms * 2 > MAX_RETRY_MS ? MAX_RETRY_MS : u->retry_ms * 2;
    }
}

/**
 * Stops for good, and tells the manager why.
 * @param u    the connection
 * @param why  what happened
 */
static void fatal(at_upstream *u, const char *why) {
    u->stopped = 1;
    drop(u, why);
    u->h.on_fatal(u, why, u->ctx);
}

/**
 * Stands by while another instance is active, also after that one has
 * replaced this one: from then on this is a new instance, without an epoch.
 * @param u  the connection
 */
static void stand_by(at_upstream *u) {
    u->epoch   = 0;
    u->waiting = 1;
    drop(u, "another instance of this manager is active; standing by");
}

/* ---- answers ---- */

/**
 * Reads an error that a master answered with.
 * @param answer   the answer: {"error": {"code", "message", "where"}}
 * @param code     set to the code, or ""
 * @param message  set to the message
 * @param size     room in message
 * @param where    set to "where", or ""; room for 64
 */
static void read_error(const at_buf *answer, const char **code, char *message, size_t size, char *where) {
    static char word[32];
    yyjson_doc *doc = yyjson_read((const char *)answer->data, answer->len, 0);
    yyjson_val *o   = yyjson_obj_get(yyjson_doc_get_root(doc), "error");
    const char *c   = yyjson_get_str(yyjson_obj_get(o, "code"));
    const char *m   = yyjson_get_str(yyjson_obj_get(o, "message"));
    const char *w   = yyjson_get_str(yyjson_obj_get(o, "where"));

    snprintf(word, sizeof word, "%s", c ? c : "");
    snprintf(message, size, "%s", m ? m : "the master's answer is not valid");
    snprintf(where, 64, "%s", w ? w : "");
    *code = word;
    yyjson_doc_free(doc);
}

/**
 * Goes on to another master: the one it asked was removed from the cluster,
 * and sends nobody on. Without others, it can only wait for a master to be at
 * that address again.
 * @param u  the connection
 */
static void removed(at_upstream *u) {
    char why[200];
    int  alone = !u->identity.nmasters;
    snprintf(why, sizeof why, "the master at %s was removed from the cluster%s", u->target, alone ? "; give this manager the address of another master" : "");
    drop(u, why);
}

/**
 * Handles a refused subscription: one that only stands by waits, also if a
 * newer instance has replaced it; any other that was replaced stops, as does
 * one that may not subscribe; and anything else is tried again.
 * @param u  the connection
 */
static void refused(at_upstream *u) {
    const char *code;
    char        message[256], why[400];
    read_error(&u->in, &code, message, sizeof message, u->other);
    snprintf(why, sizeof why, "the master refused this manager: %s", message);

    int fenced = u->status == 409 && strcmp(code, "fenced") == 0;
    if ((u->status == 409 && strcmp(code, "busy") == 0) || (fenced && u->standby)) {
        stand_by(u);
        return;
    }
    if (u->status == 403 || fenced) {
        fatal(u, why);
        return;
    }

    /* Not final: a master may be at that address again later. */
    if (u->status == 410 && strcmp(code, "removed") == 0) {
        removed(u);
        return;
    }
    drop(u, why);
}

/* ---- the stream ---- */

/**
 * Reads the instances of a history, which are written in hexadecimal.
 * @param v  the JSON array
 * @param n  set to how many
 * @return   them, to be freed; or NULL if one is not valid
 */
static uint64_t *read_history(yyjson_val *v, size_t *n) {
    size_t      i, max;
    yyjson_val *item;
    uint64_t   *all = at_xcalloc(yyjson_arr_size(v) + 1, sizeof *all);
    *n              = 0;
    yyjson_arr_foreach(v, i, max, item) {
        const char *s   = yyjson_get_str(item);
        char       *end = NULL;
        all[*n]         = s && strlen(s) == 16 ? strtoull(s, &end, 16) : 0;

        /* Instance 0 is none: no master leads it. */
        if (!all[(*n)++] || *end) {
            free(all);
            return NULL;
        }
    }
    return all;
}

/**
 * Checks the instance that a master leads, and writes it down if the manager
 * goes with it.
 * @param u  the connection
 * @param o  what "subscribed" says
 * @return   nonzero if the manager may be led by it
 */
static int check_instance(at_upstream *u, yyjson_val *o) {
    size_t      n          = 0;
    const char *hex        = yyjson_get_str(yyjson_obj_get(o, "instance"));
    uint64_t    instance   = hex ? strtoull(hex, NULL, 16) : 0;
    uint64_t    generation = yyjson_get_uint(yyjson_obj_get(o, "generation"));
    uint64_t   *history    = read_history(yyjson_obj_get(o, "history"), &n);
    char        why[256];

    if (!history) {
        complain(u, "the master's history of its instance is not valid");
        return 0;
    }
    int ok = at_identity_check(&u->identity, instance, generation, history, n, why, sizeof why);
    free(history);
    if (!ok) {
        complain(u, why);
        return 0;
    }

    /* It goes with this one from now on, and keeps the masters it knows. */
    at_identity now = u->identity;
    now.instance    = instance;
    now.generation  = generation;

    if (u->identity.instance && instance != u->identity.instance) {
        at_log("the masters lead instance %016llx now, which a recovery made from %016llx", (unsigned long long)instance, (unsigned long long)u->identity.instance);
    }
    if ((now.instance != u->identity.instance || now.generation != u->identity.generation) && !at_identity_save(&now, u->identity_file)) {
        at_log("cannot write %s", u->identity_file);
    }
    u->identity = now;
    return 1;
}

/**
 * Keeps the masters that the leader told of, if they are new.
 * @param ctx      the connection
 * @param masters  their API addresses
 * @param n        how many; 0 if it did not tell
 */
static void on_masters(void *ctx, const at_master_addr *masters, size_t n) {
    at_upstream *u   = ctx;
    at_identity  now = u->identity;
    u->query         = NULL;
    if (!n) {
        return;
    }

    /* The unused entries are zero, as in what was read, so that the same list compares equal. */
    now.nmasters = n;
    memset(now.masters, 0, sizeof now.masters);
    memcpy(now.masters, masters, n * sizeof *masters);
    if (now.nmasters == u->identity.nmasters && memcmp(now.masters, u->identity.masters, sizeof now.masters) == 0) {
        return;
    }

    if (!at_identity_save(&now, u->identity_file)) {
        at_log("cannot write %s", u->identity_file);
    }
    u->identity = now;
}

/**
 * Asks the master it is subscribed at where all masters are, unless it is
 * asking already.
 * @param u  the connection
 */
static void ask_masters(at_upstream *u) {
    if (u->query || !u->subscribed) {
        return;
    }
    u->query = at_masters_ask(u->loop, u->tls, u->target, on_masters, u);
}

/**
 * Asks for the masters again now and then: some may have been added, removed
 * or moved since. One question that is still not answered is given up.
 * @param timer  the timer
 */
static void on_refresh(uv_timer_t *timer) {
    at_upstream *u = timer->data;
    at_masters_cancel(u->query);
    u->query = NULL;
    ask_masters(u);
}

/**
 * Handles the first event: which instance of the manager this is, and of
 * which instance of the cluster.
 * @param u  the connection
 * @param o  what "subscribed" says
 */
static void subscribed(at_upstream *u, yyjson_val *o) {
    const char *stream = yyjson_get_str(yyjson_obj_get(o, "stream"));
    uint64_t    epoch  = yyjson_get_uint(yyjson_obj_get(o, "epoch"));
    if (!stream || !epoch || strlen(stream) >= sizeof u->stream_id) {
        drop(u, "the master's answer is not valid");
        return;
    }
    if (!check_instance(u, o)) {
        drop(u, "this manager does not go with the instance of the cluster that the master leads");
        return;
    }

    snprintf(u->stream_id, sizeof u->stream_id, "%s", stream);
    u->epoch        = epoch;
    u->subscribed   = 1;
    u->waiting      = 0;
    u->retry_ms     = RETRY_MS;
    u->complaint[0] = '\0';

    /* Next time it starts with this one, and learns where the others are. */
    snprintf(u->leader, sizeof u->leader, "%s", u->target);
    u->turn = 0;
    ask_masters(u);
    u->h.on_ready(u, u->ctx);
}

/**
 * Handles the last event of a stream that the master ends: one that a newer
 * instance has taken over stands by, if it may, or stops; one whose
 * certificate is blocked stops.
 * @param u  the connection
 * @param o  what "error" says
 */
static void stream_error(at_upstream *u, yyjson_val *o) {
    const char *code    = yyjson_get_str(yyjson_obj_get(o, "code"));
    const char *message = yyjson_get_str(yyjson_obj_get(o, "message"));
    char        why[300];
    snprintf(why, sizeof why, "the master ended the stream: %s", message ? message : "");

    if (code && strcmp(code, "fenced") == 0 && u->standby) {
        u->other[0] = '\0'; /* the master does not say where it is */
        stand_by(u);
        return;
    }
    if (code && (strcmp(code, "fenced") == 0 || strcmp(code, "denied") == 0)) {
        fatal(u, why);
        return;
    }
    drop(u, why);
}

/**
 * Hands on an event as the message that a session would have brought.
 * @param u     the connection
 * @param root  the event
 */
static void hand_on(at_upstream *u, yyjson_val *root) {
    uint16_t type;
    at_buf   b = { 0 };
    if (at_inbound_event(root, u->id, &type, &b)) {
        at_frame f = { type, 0, 0, b.data, b.len };
        u->h.on_message(u, &f, u->ctx);
    }
    at_buf_free(&b);
}

/**
 * Handles an event of the stream.
 * @param u     the connection
 * @param line  the event, a line of JSON
 * @param len   its length
 */
static void handle_line(at_upstream *u, const char *line, size_t len) {
    yyjson_doc *doc   = yyjson_read(line, len, 0);
    yyjson_val *root  = yyjson_doc_get_root(doc);
    yyjson_val *first = yyjson_obj_get(root, "subscribed");
    yyjson_val *error = yyjson_obj_get(root, "error");

    /* The first event says what the master leads; heartbeats only show that it is there. */
    if (!yyjson_is_obj(root)) {
        drop(u, "the master sent something that is not JSON");
    } else if (!u->subscribed) {
        first ? subscribed(u, first) : drop(u, "the master did not say what it leads");
    } else if (error) {
        stream_error(u, error);
    } else if (!yyjson_obj_get(root, "heartbeat")) {
        hand_on(u, root);
    }

    yyjson_doc_free(doc);
}

/**
 * Handles the events that have come completely, a line each.
 * @param u  the connection
 */
static void handle_lines(at_upstream *u) {
    size_t done = 0;
    while (u->stream && done < u->in.len) {
        const char *start = (const char *)u->in.data + done;
        const char *end   = memchr(start, '\n', u->in.len - done);
        if (!end) {
            break;
        }
        handle_line(u, start, (size_t)(end - start));
        done += (size_t)(end - start) + 1;
    }

    /* What is left is the start of the next event; drop may have freed it. */
    if (u->in.len && done) {
        memmove(u->in.data, u->in.data + done, u->in.len - done);
        u->in.len -= done;
    }
}

/* ---- the connection of the stream ---- */

/**
 * Called when the answer to the subscription begins: a stream, a redirect to
 * the leader, or a refusal.
 * @param c         the connection
 * @param status    the HTTP status
 * @param location  where the leader is, for a redirect
 * @param ctx       the connection to the masters
 */
static void on_stream_head(at_httpc *c, int status, const char *location, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    u->status = status;
    if (status != 307) {
        return;
    }

    /* The leader's API address. */
    if (!at_httpc_where(location, u->target, sizeof u->target) || ++u->redirects > REDIRECTS) {
        drop(u, "the master's redirect leads nowhere");
        return;
    }

    at_httpc_close(u->stream);
    u->stream = NULL;
    open_stream(u);
}

/**
 * Called with part of the answer: events, or the body of a refusal.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   the connection to the masters
 */
static void on_stream_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    u->heard = uv_now(u->loop);

    if (u->in.len + n > (u->status == 200 ? ATLAS_LINE_MAX : ANSWER_MAX)) {
        drop(u, "the master sent too much at once");
        return;
    }

    at_buf_add(&u->in, data, n);
    if (u->status == 200) {
        handle_lines(u);
    }
}

/**
 * Called when the answer is complete: a stream that the master ended, or a
 * refusal.
 * @param c    the connection
 * @param ctx  the connection to the masters
 */
static void on_stream_end(at_httpc *c, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    if (u->status == 200) {
        drop(u, "the master ended the stream");
        return;
    }
    refused(u);
}

/**
 * Called when the connection of the stream is gone.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  the connection to the masters
 */
static void on_stream_gone(at_httpc *c, const char *why, void *ctx) {
    at_upstream *u = ctx;
    char         text[300];
    (void)c;
    u->stream = NULL;
    snprintf(text, sizeof text, "lost the master at %s: %s", u->target, why);
    drop(u, text);
}

/**
 * Subscribes: as a new instance of the manager, or with its epoch as the same
 * one again.
 * @param u  the connection
 */
static void open_stream(at_upstream *u) {
    static const at_httpc_handlers handlers = { on_stream_head, on_stream_body, on_stream_end, on_stream_gone };
    char                           body[256];
    int                            n = snprintf(body, sizeof body, "{\"subscribe\":{\"id\":\"%s\"", u->id);
    if (u->epoch) {
        n += snprintf(body + n, sizeof body - (size_t)n, ",\"epoch\":%llu", (unsigned long long)u->epoch);
    }
    n += snprintf(body + n, sizeof body - (size_t)n, "%s}}", u->standby ? ",\"standby\":true" : "");

    u->status = 0;
    u->heard  = uv_now(u->loop);
    u->stream = at_httpc_open(u->loop, u->target, u->tls, &handlers, u);
    if (!u->stream) {
        drop(u, "the master's address is not valid");
        return;
    }
    at_httpc_send(u->stream, "POST", PATH, "", body, (size_t)n);
}

/* ---- calls ---- */

/**
 * Takes the first call out of the line, and sends the next.
 * @param u  the connection
 */
static void next_call(at_upstream *u) {
    if (u->calling && u->nqueue) {
        at_buf_free(&u->queue[0]);
        memmove(u->queue, u->queue + 1, --u->nqueue * sizeof *u->queue);
    }
    u->calling = 0;
    pump(u);
}

/**
 * Called when the answer to a call begins.
 * @param c         the connection
 * @param status    the HTTP status: 202 if it was taken
 * @param location  not used
 * @param ctx       the connection to the masters
 */
static void on_call_head(at_httpc *c, int status, const char *location, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    (void)location;
    u->call_status = status;
    at_buf_free(&u->call_answer);
}

/**
 * Called with part of the answer to a call: why it was refused.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   the connection to the masters
 */
static void on_call_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    if (u->call_answer.len + n <= ANSWER_MAX) {
        at_buf_add(&u->call_answer, data, n);
    }
}

/**
 * Called when the answer to a call is complete. What became of it comes on
 * the stream; a refusal is written down.
 * @param c    the connection
 * @param ctx  the connection to the masters
 */
static void on_call_end(at_httpc *c, void *ctx) {
    at_upstream *u = ctx;
    const char  *code;
    char         message[256], where[64];
    (void)c;
    if (u->call_status != 202) {
        read_error(&u->call_answer, &code, message, sizeof message, where);
        at_log("the master refused a call: %s", message);
    }
    next_call(u);
}

/**
 * Called when the connection of the calls is gone. Whether the call that was
 * on its way arrived shows on the stream, as it would after a lost session.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  the connection to the masters
 */
static void on_call_gone(at_httpc *c, const char *why, void *ctx) {
    at_upstream *u = ctx;
    (void)c;
    (void)why;
    u->calls = NULL;
    next_call(u);
}

/**
 * Sends the first call that waits, on the connection of the calls, to the
 * master that the stream comes from.
 * @param u  the connection
 */
static void pump(at_upstream *u) {
    static const at_httpc_handlers handlers = { on_call_head, on_call_body, on_call_end, on_call_gone };
    char                           header[96];
    if (u->calling || !u->nqueue || !u->subscribed) {
        return;
    }
    if (!u->calls && !(u->calls = at_httpc_open(u->loop, u->target, u->tls, &handlers, u))) {
        drop_calls(u);
        return;
    }

    snprintf(header, sizeof header, "Atlas-Stream-Id: %s\r\n", u->stream_id);
    u->calling = 1;
    at_httpc_send(u->calls, "POST", PATH, header, u->queue[0].data, u->queue[0].len);
}

/**
 * Sends what a session would have carried, as a call. Subscribing needs no
 * call: the stream tells everything.
 * @param u        the connection
 * @param type     the message type
 * @param request  not used: the API has none
 * @param payload  the message
 * @return         AT_OK, or an AT_ERR_* if it cannot go
 */
int at_upstream_send(at_upstream *u, uint16_t type, uint64_t request, const at_buf *payload) {
    at_buf body = { 0 };
    (void)request;
    int r = at_outbound_call(type, payload, &body);
    if (r != AT_OUTBOUND_CALL) {
        return r == AT_OUTBOUND_NONE ? AT_OK : AT_ERR_INVALID;
    }

    if (u->stopped || !u->subscribed || u->nqueue == CALLS_MAX) {
        at_buf_free(&body);
        return u->nqueue == CALLS_MAX ? AT_ERR_SLOW : AT_ERR_NOT_OPEN;
    }
    u->queue              = at_xrealloc(u->queue, (u->nqueue + 1) * sizeof *u->queue);
    u->queue[u->nqueue++] = body;
    pump(u);
    return AT_OK;
}

/* ---- starting and stopping ---- */

/**
 * Looks every few seconds whether the master is still there.
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    at_upstream *u     = timer->data;
    uint64_t     quiet = uv_now(u->loop) - u->heard;
    if (!u->stream) {
        return;
    }
    if (u->subscribed && quiet > SILENCE_MS) {
        drop(u, "nothing heard from the master for a minute");
    } else if (!u->subscribed && quiet > CONNECT_MS) {
        drop(u, "the master does not answer");
    }
}

/**
 * Checks the options.
 * @param o     the options
 * @param tls   the certificates, or NULL
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero if they are valid
 */
static int options_valid(const at_upstream_options *o, const at_tls *tls, char *why, size_t size) {
    struct sockaddr_storage sa;
    if (!o->master || at_addr_parse(o->master, &sa) != AT_OK || strlen(o->master) > AT_ADDR_MAX) {
        snprintf(why, size, "%s is not a valid address of a master's API", o->master ? o->master : "nothing");
        return 0;
    }

    /* Plain HTTP only on this machine (docs/managers.md). */
    if (!tls && !at_addr_loopback(&sa)) {
        snprintf(why, size, "without --tls, a manager connects to a master on this machine only");
        return 0;
    }
    if (!o->id || !at_id_valid(o->id)) {
        snprintf(why, size, "the manager's ID is not valid");
        return 0;
    }
    return 1;
}

/**
 * Starts connecting to the masters.
 * @param net   the network: its loop, and the manager's certificates
 * @param o     the options
 * @param h     what to call
 * @param ctx   passed to them
 * @param why   set to what is wrong, if it cannot start
 * @param size  room in why
 * @return      the connection, or NULL
 */
at_upstream *at_upstream_start(at_net *net, const at_upstream_options *o, const at_upstream_handlers *h, void *ctx, char *why, size_t size) {
    at_tls     *tls = at_net_tls(net);
    at_identity have;
    if (!options_valid(o, tls, why, size) || !at_identity_load(&have, o->identity_file, why, size)) {
        return NULL;
    }

    at_upstream *u = at_xcalloc(1, sizeof *u);
    u->loop        = at_net_loop(net);
    u->tls         = tls;
    u->h           = *h;
    u->ctx         = ctx;

    u->standby       = o->standby;
    u->identity_file = o->identity_file;
    u->identity      = have;
    u->retry_ms      = RETRY_MS;

    snprintf(u->master, sizeof u->master, "%s", o->master);
    snprintf(u->target, sizeof u->target, "%s", o->master);
    snprintf(u->id, sizeof u->id, "%s", o->id);

    uv_timer_init(u->loop, &u->tick);
    uv_timer_init(u->loop, &u->retry);
    uv_timer_init(u->loop, &u->refresh);
    u->tick.data = u->retry.data = u->refresh.data = u;
    uv_timer_start(&u->tick, on_tick, TICK_MS, TICK_MS);
    uv_timer_start(&u->refresh, on_refresh, REFRESH_MS, REFRESH_MS);
    open_stream(u);
    return u;
}

/**
 * Tells whether another instance is active, and this one waits.
 * @param u  the connection
 * @return   nonzero if it does
 */
int at_upstream_waiting(const at_upstream *u) {
    return u->waiting;
}

/**
 * Tells where the instance is that this one waits for.
 * @param u  the connection
 * @return   its address, without a port; or "" if that is not known
 */
const char *at_upstream_other(const at_upstream *u) {
    return u->other;
}

/**
 * Tells what the manager keeps of the cluster, with where the masters are: for
 * what else of the process needs to find them. It stays valid until
 * at_upstream_stop.
 * @param u  the connection
 * @return   what it keeps
 */
const at_identity *at_upstream_known(const at_upstream *u) {
    return &u->identity;
}

/**
 * Frees the connection once its timers are closed.
 * @param h  a timer
 */
static void on_timer_closed(uv_handle_t *h) {
    at_upstream *u = h->data;
    if (--u->handles > 0) {
        return;
    }
    free(u->queue);
    at_buf_free(&u->in);
    at_buf_free(&u->call_answer);
    free(u);
}

/**
 * Stops connecting, and frees the connection once the loop has closed what it
 * used. The manager is not told.
 * @param u  the connection, or NULL
 */
void at_upstream_stop(at_upstream *u) {
    if (!u || u->handles) {
        return;
    }
    u->stopped = 1;
    if (u->stream) {
        at_httpc_close(u->stream);
    }
    u->stream     = NULL;
    u->subscribed = 0;
    drop_calls(u);

    at_masters_cancel(u->query);
    u->query = NULL;

    u->handles = 3;
    uv_close((uv_handle_t *)&u->tick, on_timer_closed);
    uv_close((uv_handle_t *)&u->retry, on_timer_closed);
    uv_close((uv_handle_t *)&u->refresh, on_timer_closed);
}
