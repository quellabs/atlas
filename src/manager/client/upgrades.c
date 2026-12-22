#include "manager/client/upgrades.h"

#include "core/util.h"
#include "manager/client/masters.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/register.h"
#include "upgrade/updater.h"
#include "web/httpc.h"

#include <stdio.h>
#include <string.h>
#include <yyjson.h>

#define SILENCE_MS     60000 /* nothing heard for this long: the master is gone. It beats every 15 s */
#define CONNECT_MS     15000 /* to be answered at all */
#define TICK_MS        5000
#define RETRY_MS       1000
#define MAX_RETRY_MS   5000
#define REDIRECTS      4                              /* in a row: more is a loop */
#define ATLAS_LINE_MAX (2u * AT_MAX_DOCUMENT + 4096u) /* an order, in hexadecimal */
#define CALLS_MAX      4                              /* that wait to be sent */

/* A request other than the registration: for a piece, or a refusal. */
typedef struct {
    at_buf   body;
    int      piece; /* it asks for want */
    at_piece want;
} call;

static at_net    *net;
static uv_loop_t *loop;
static at_tls    *tls;
static char       master[AT_ADDR_MAX + 1]; /* where it enters the cluster */
static char       target[AT_ADDR_MAX + 1]; /* where it was sent: the leader */
static char       leader[AT_ADDR_MAX + 1]; /* where it was registered last, or "" */
static size_t     turn;                    /* masters tried since then */

static const at_identity *known; /* the subscription's, with where the masters are */
static int                ready; /* the process does its work */
static int                stopped;
static char               complaint[256]; /* what went wrong last, so that it is told once */

/* The registration. */
static at_httpc  *stream;
static at_httpc  *before; /* the one that it takes the place of, until it is registered; or NULL */
static int        told;   /* it says that the process does its work */
static int        status, redirects, registered;
static at_buf     in;
static uint64_t   heard, retry_ms = RETRY_MS;
static uv_timer_t tick, retry;

/* Calls, one at a time on a connection of their own. */
static at_httpc *calls;
static int       calling, call_status;
static at_buf    answer;
static call      queue[CALLS_MAX];
static size_t    nqueue;

static void open_stream(void);
static void pump(void);
static void feed(uint16_t type, const at_buf *b);

/* ---- the registration ---- */

/**
 * Called when it is time to register again: at the leader it was with, the
 * address it was given, then the other masters, in turn. One that does not
 * lead sends it on.
 * @param timer  the timer
 */
static void on_retry(uv_timer_t *timer) {
    (void)timer;
    if (stopped || stream) {
        return;
    }
    snprintf(target, sizeof target, "%s", at_masters_pick(known, master, leader, turn++));
    redirects = 0;
    open_stream();
}

/**
 * Closes the registration that another one took the place of, if there is one.
 */
static void close_before(void) {
    if (before) {
        at_httpc_close(before);
    }
    before = NULL;
}

/**
 * Registers again, as something has changed. The registration so far stays
 * until the leader has the new one, which takes its place there: without one,
 * the process would be away for a moment.
 */
static void register_again(void) {
    close_before();
    before     = stream;
    registered = 0;
    redirects  = 0;
    at_buf_free(&in);
    open_stream();
}

/**
 * Ends the registration, and registers again after a while.
 * @param why  what happened
 */
static void drop(const char *why) {
    close_before();
    if (stream) {
        at_httpc_close(stream);
    }
    stream     = NULL;
    registered = 0;
    at_buf_free(&in);

    /* Told once, not every few seconds. */
    if (strcmp(complaint, why) != 0) {
        snprintf(complaint, sizeof complaint, "%s", why);
        at_log("registration for upgrades: %s", why);
    }
    if (!stopped) {
        uv_timer_start(&retry, on_retry, retry_ms, 0);
        retry_ms = retry_ms * 2 > MAX_RETRY_MS ? MAX_RETRY_MS : retry_ms * 2;
    }
}

/**
 * Handles the leader's order to upgrade.
 * @param v  what follows "upgrade"
 */
static void ordered(yyjson_val *v) {
    at_arena   arena   = { 0 };
    at_program program = { 0 };
    at_buf     encoded = { 0 };
    if (at_register_program(v, &arena, &program, &encoded)) {
        feed(AT_MSG_UPGRADE, &encoded);
    } else {
        drop("the master's order is not valid");
    }
    at_arena_free(&arena);
    at_buf_free(&encoded);
}

/**
 * Handles a line of the registration.
 * @param line  the line, of JSON
 * @param len   its length
 */
static void handle_line(const char *line, size_t len) {
    yyjson_doc *doc  = yyjson_read(line, len, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *v;
    if (!yyjson_is_obj(root)) {
        drop("the master sent something that is not JSON");
        yyjson_doc_free(doc);
        return;
    }

    /* Heartbeats only show that the master is there. */
    if (yyjson_obj_get(root, "registered")) {
        registered   = 1;
        retry_ms     = RETRY_MS;
        complaint[0] = '\0';
        turn         = 0;

        snprintf(leader, sizeof leader, "%s", target);
        close_before();
    } else if ((v = yyjson_obj_get(root, "upgrade"))) {
        ordered(v);
    }

    /* The last line says why the master ends the registration. */
    if ((v = yyjson_obj_get(root, "error"))) {
        const char *message = yyjson_get_str(yyjson_obj_get(v, "message"));
        drop(message ? message : "the master ended it");
    }
    yyjson_doc_free(doc);
}

/**
 * Handles the lines that have come completely.
 */
static void handle_lines(void) {
    size_t done = 0;
    for (;;) {
        const char *start = (const char *)in.data + done;
        const char *end   = stream ? memchr(start, '\n', in.len - done) : NULL;
        if (!end) {
            break;
        }
        done += (size_t)(end - start) + 1;
        handle_line(start, (size_t)(end - start));
    }

    /* What is left is the start of the next line; drop may have freed it. */
    if (in.len && done) {
        memmove(in.data, in.data + done, in.len - done);
        in.len -= done;
    }
}

/**
 * Called when the answer to the registration begins: a stream of lines, a
 * redirect to the leader, or a refusal.
 * @param c         the connection
 * @param code      the HTTP status
 * @param location  where the leader is, for a redirect
 * @param ctx       not used
 */
static void on_stream_head(at_httpc *c, int code, const char *location, void *ctx) {
    (void)c;
    (void)ctx;
    status = code;
    if (code != 307) {
        return;
    }

    /* To the leader's API address. */
    if (!at_httpc_where(location, target, sizeof target) || ++redirects > REDIRECTS) {
        drop("the master's redirect leads nowhere");
        return;
    }
    at_httpc_close(stream);
    stream = NULL;
    open_stream();
}

/**
 * Called with part of the answer: lines, or why it was refused. The process may
 * have begun to do its work while it was registering, which the leader is told
 * once it is registered: of two registrations under way, either could be last.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   not used
 */
static void on_stream_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    (void)ctx;
    if (c == before) {
        return;
    }
    heard = uv_now(loop);

    if (in.len + n > ATLAS_LINE_MAX) {
        drop("the master sent too much at once");
        return;
    }
    at_buf_add(&in, data, n);
    if (status == 200) {
        handle_lines();
    }
    if (registered && !stopped && told != ready) {
        register_again();
    }
}

/**
 * Called when the answer is complete: the master ended the registration, or
 * refused it.
 * @param c    the connection
 * @param ctx  not used
 */
static void on_stream_end(at_httpc *c, void *ctx) {
    (void)ctx;
    if (c == before) {
        close_before();
        return;
    }
    if (status == 200) {
        drop("the master ended it");
        return;
    }

    /* A refusal says why. */
    yyjson_doc *doc     = yyjson_read((const char *)in.data, in.len, 0);
    yyjson_val *error   = yyjson_obj_get(yyjson_doc_get_root(doc), "error");
    const char *message = yyjson_get_str(yyjson_obj_get(error, "message"));
    char        why[300];
    snprintf(why, sizeof why, "the master refused it: %s", message ? message : "no reason given");
    yyjson_doc_free(doc);
    drop(why);
}

/**
 * Called when the connection of the registration is gone.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  not used
 */
static void on_stream_gone(at_httpc *c, const char *why, void *ctx) {
    char text[300];
    (void)ctx;
    if (c == before) {
        before = NULL;
        return;
    }

    stream = NULL;
    snprintf(text, sizeof text, "lost the master at %s: %s", target, why);
    drop(text);
}

/**
 * Registers: with the number of this process, which stays the same through
 * upgrades, the program that it runs, and whether it does its work.
 */
static void open_stream(void) {
    static const at_httpc_handlers handlers = { on_stream_head, on_stream_body, on_stream_end, on_stream_gone };
    at_buf                         body     = { 0 };
    at_register_request(&body, at_keeper_process(), at_install_self(), ready);

    told   = ready;
    status = 0;
    heard  = uv_now(loop);
    stream = at_httpc_open(loop, target, tls, &handlers, NULL);

    if (stream) {
        at_httpc_send(stream, "POST", AT_REGISTER_PATH, "", body.data, body.len);
    }
    at_buf_free(&body);
    if (!stream) {
        drop("the master's address is not valid");
    }
}

/* ---- calls ---- */

/**
 * Hands the updater a piece that has come, or an empty one if it has not: the
 * updater then gives up, and says so.
 * @param want  the piece that was asked for
 * @param data  its bytes
 * @param len   how many
 */
static void piece_arrived(const at_piece *want, const uint8_t *data, size_t len) {
    at_piece m = *want;
    at_buf   b = { 0 };
    m.data     = data;
    m.len      = (uint32_t)len;
    if (len && at_encode_piece(&b, &m) != AT_OK) {
        at_buf_free(&b);
    }
    feed(AT_MSG_PIECE, &b);
    at_buf_free(&b);
}

/**
 * Ends the call that was on its way, and sends the next.
 * @param ok  whether it was answered as it should be
 */
static void finish_call(int ok) {
    if (!calling || !nqueue) {
        return;
    }
    call done = queue[0];
    memmove(queue, queue + 1, --nqueue * sizeof *queue);
    calling = 0;

    /* The updater asks for the next piece, which then waits in line. */
    if (done.piece) {
        piece_arrived(&done.want, ok ? answer.data : NULL, ok ? answer.len : 0);
    }
    at_buf_free(&done.body);
    pump();
}

/**
 * Called when the answer to a call begins.
 * @param c         the connection
 * @param code      the HTTP status
 * @param location  not used
 * @param ctx       not used
 */
static void on_call_head(at_httpc *c, int code, const char *location, void *ctx) {
    (void)c;
    (void)location;
    (void)ctx;
    call_status = code;
    at_buf_free(&answer);
}

/**
 * Called with part of the answer to a call: a piece, or why it was refused.
 * @param c     the connection
 * @param data  the part
 * @param n     its length
 * @param ctx   not used
 */
static void on_call_body(at_httpc *c, const char *data, size_t n, void *ctx) {
    (void)c;
    (void)ctx;
    if (answer.len + n <= AT_MAX_PIECE) {
        at_buf_add(&answer, data, n);
    }
}

/**
 * Called when the answer to a call is complete.
 * @param c    the connection
 * @param ctx  not used
 */
static void on_call_end(at_httpc *c, void *ctx) {
    (void)c;
    (void)ctx;
    finish_call(call_status == 200 || call_status == 202);
}

/**
 * Called when the connection of the calls is gone.
 * @param c    the connection, which has closed itself
 * @param why  what happened
 * @param ctx  not used
 */
static void on_call_gone(at_httpc *c, const char *why, void *ctx) {
    (void)c;
    (void)why;
    (void)ctx;
    calls = NULL;
    finish_call(0);
}

/**
 * Sends the first call that waits, to the master that leads.
 */
static void pump(void) {
    static const at_httpc_handlers handlers = { on_call_head, on_call_body, on_call_end, on_call_gone };
    if (calling || !nqueue || stopped) {
        return;
    }
    if (!calls && !(calls = at_httpc_open(loop, target, tls, &handlers, NULL))) {
        calling = 1;
        finish_call(0);
        return;
    }

    calling = 1;
    at_httpc_send(calls, "POST", AT_REGISTER_PATH, "", queue[0].body.data, queue[0].body.len);
}

/**
 * Puts a call in line.
 * @param c  the call, which is taken over
 */
static void enqueue(call *c) {
    if (nqueue == CALLS_MAX) {
        at_buf_free(&c->body);
        return;
    }
    queue[nqueue++] = *c;
    pump();
}

/**
 * Sends what the updater would have sent on a session: it asks for a piece of
 * the program, or says that it does not take it.
 * @param ctx   not used
 * @param type  the message type
 * @param b     the message
 */
static void line_send(void *ctx, uint16_t type, const at_buf *b) {
    at_arena         arena = { 0 };
    at_master_result result;
    call             c = { 0 };
    (void)ctx;

    if (type == AT_MSG_PIECE_GET && at_decode_piece(&arena, b->data, b->len, &c.want) == AT_OK) {
        c.piece = 1;
        at_register_piece(&c.body, &c.want);
        enqueue(&c);
    } else if (type == AT_MSG_UPGRADE_RESULT && at_decode_master_result(&arena, b->data, b->len, &result) == AT_OK && !result.ok) {
        at_register_refused(&c.body, at_keeper_process(), result.message);
        enqueue(&c);
    }
    at_arena_free(&arena);
}

/**
 * Hands the updater what a session would have brought it. If it has put the
 * new program in place, the process stops, for the keeper to start that.
 * @param type  the message type
 * @param b     the message
 */
static void feed(uint16_t type, const at_buf *b) {
    at_frame f    = { type, 0, 0, b->data, b->len };
    at_line  line = { .send = line_send };
    if (at_updater_message(net, line, &f) == AT_UPDATER_RESTART) {
        at_upgrades_stop();
        at_net_stop(net);
    }
}

/* ---- starting and stopping ---- */

/**
 * Looks every few seconds whether the master is still there.
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    uint64_t quiet = uv_now(loop) - heard;
    (void)timer;
    if (!stream) {
        return;
    }
    if (registered && quiet > SILENCE_MS) {
        drop("nothing heard from the master for a minute");
    } else if (!registered && quiet > CONNECT_MS) {
        drop("the master does not answer");
    }
}

/**
 * Starts registering. Without TLS, nothing is upgraded.
 * @param n      the network: its loop, and the manager's certificates
 * @param addr   one master's API address
 * @param masts  what the subscription keeps, with where the masters are; it must stay until at_upgrades_stop
 */
void at_upgrades_start(at_net *n, const char *addr, const at_identity *masts) {
    if (!at_net_tls(n)) {
        return;
    }
    known = masts;
    net   = n;
    loop  = at_net_loop(n);
    tls   = at_net_tls(n);
    snprintf(master, sizeof master, "%s", addr);
    snprintf(target, sizeof target, "%s", addr);

    uv_timer_init(loop, &tick);
    uv_timer_init(loop, &retry);
    uv_timer_start(&tick, on_tick, TICK_MS, TICK_MS);
    open_stream();
}

/**
 * Says that the process does its work: it is subscribed, or stands by. The
 * leader hears so at once, as an upgrade waits for that; or once the process
 * is registered: see on_stream_body.
 */
void at_upgrades_ready(void) {
    if (ready || stopped) {
        return;
    }
    ready = 1;
    if (registered) {
        register_again();
    }
}

/**
 * Stops registering.
 */
void at_upgrades_stop(void) {
    if (stopped || !net) {
        return;
    }
    stopped = 1;

    close_before();
    if (stream) {
        at_httpc_close(stream);
    }
    if (calls) {
        at_httpc_close(calls);
    }
    stream = calls = NULL;
    uv_close((uv_handle_t *)&tick, NULL);
    uv_close((uv_handle_t *)&retry, NULL);
}
