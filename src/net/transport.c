#include "atlas/net.h"
#include "net/frame.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define BACKLOG     1024
#define READ_BUFFER 65536
#define FLUSH_MS    2000

enum conn_state {
    CONNECTING,
    OPEN,
    FLUSHING,
    CLOSING
};

struct at_conn {
    uv_tcp_t        tcp;
    uv_connect_t    connect_req;
    uv_shutdown_t   shutdown_req;
    at_net         *net;
    at_conn        *prev, *next;
    at_handlers     h;
    void           *ctx;
    void           *data;
    at_parser       parser;
    uint64_t        last_rx, last_tx;
    uint64_t        deadline; /* 0 = none */
    enum conn_state state;
    int             reason;
    int             paused;
    int             silent; /* never reached the application, so no on_close */
};

typedef struct listener {
    uv_tcp_t         tcp;
    at_net          *net;
    struct listener *prev, *next;
    at_handlers      h;
    void            *ctx;
} listener;

struct at_net {
    uv_loop_t      loop;
    uv_timer_t     sweep;
    uint64_t       sweep_ms, last_sweep;
    at_net_options opt;
    at_conn       *conns;
    listener      *listeners;
    size_t         handles; /* ours that libuv has not finished closing */
    int            stopping;
    /* libuv calls the read callback straight after the alloc callback, so all
     * connections can share one buffer. */
    char read_buf[READ_BUFFER];
};

typedef struct {
    uv_write_t req;
    uint8_t    bytes[]; /* header + payload */
} write_op;

/**
 * Names the reason a connection closed.
 *
 * @param reason  an at_close_reason
 * @return        the name
 */
const char *at_close_reason_name(int reason) {
    static const char *const names[AT_CLOSE_REASONS] = {
        "local",
        "peer",
        "connect-failed",
        "timeout",
        "slow",
        "protocol",
        "error",
        "shutdown",
    };
    return reason >= 0 && reason < AT_CLOSE_REASONS ? names[reason] : "unknown";
}

/**
 * Returns the default options: ping after 5 seconds, close after 15 seconds
 * of silence or 8 MiB of unsent data.
 *
 * @return  the options
 */
at_net_options at_net_defaults(void) {
    at_net_options o = { 5000, 15000, 8u * 1024u * 1024u };
    return o;
}

/* ---- closing ---- */

/**
 * Called when libuv has closed a connection: tells the application and frees
 * it.
 *
 * @param handle  the connection's handle
 */
static void on_conn_closed(uv_handle_t *handle) {
    at_conn *c   = handle->data;
    at_net  *net = c->net;
    if (c->prev) {
        c->prev->next = c->next;
    } else {
        net->conns = c->next;
    }
    if (c->next) {
        c->next->prev = c->prev;
    }
    net->handles--;

    at_parser_free(&c->parser);
    if (!c->silent && c->h.on_close) {
        c->h.on_close(c, c->reason, c->ctx);
    }
    free(c);
}

/**
 * Starts closing a connection. Does nothing if it is already closing.
 *
 * @param c       the connection
 * @param reason  why, an at_close_reason
 */
static void conn_close(at_conn *c, int reason) {
    if (c->state == CLOSING) {
        return;
    }
    c->state  = CLOSING;
    c->reason = reason;
    uv_close((uv_handle_t *)&c->tcp, on_conn_closed);
}

/**
 * Closes a connection. Frames still queued are dropped.
 *
 * @param c  the connection
 */
void at_close(at_conn *c) {
    conn_close(c, AT_CLOSE_LOCAL);
}

/**
 * Called when the queued frames have been sent. On success it waits for the
 * peer to close: closing first could discard data it has not read yet. The
 * deadline bounds the wait.
 *
 * @param req     the shutdown request
 * @param status  negative if it failed
 */
static void on_flushed(uv_shutdown_t *req, int status) {
    /* On success, wait for the peer to close: closing first could discard data
     * it has not read yet. The deadline bounds the wait. */
    if (status < 0) {
        conn_close(req->handle->data, AT_CLOSE_LOCAL);
    }
}

/**
 * Closes a connection, but delivers the queued frames first, for up to 2
 * seconds. Nothing more can be sent, and nothing more is received.
 *
 * @param c  the connection
 */
void at_close_flush(at_conn *c) {
    if (c->state != OPEN) {
        if (c->state == CONNECTING) {
            conn_close(c, AT_CLOSE_LOCAL);
        }
        return;
    }
    c->state = FLUSHING;
    at_set_deadline(c, FLUSH_MS);
    if (uv_shutdown(&c->shutdown_req, (uv_stream_t *)&c->tcp, on_flushed) != 0) {
        conn_close(c, AT_CLOSE_LOCAL);
    }
}

/**
 * Closes the connection unless this is called again in time. Accurate to
 * about a second.
 *
 * @param c   the connection
 * @param ms  how long it has, in milliseconds; 0 cancels the deadline
 */
void at_set_deadline(at_conn *c, uint32_t ms) {
    c->deadline = ms ? uv_now(&c->net->loop) + ms : 0;
}

/**
 * Lowers the largest payload accepted from a peer.
 *
 * @param c    the connection
 * @param max  in bytes
 */
void at_set_max_payload(at_conn *c, uint32_t max) {
    c->parser.max = max;
}

/* ---- reading ---- */

/**
 * Gives libuv the shared buffer to read into.
 *
 * @param handle     the connection's handle
 * @param suggested  the size libuv suggests
 * @param buf        set to the buffer
 */
static void on_alloc(uv_handle_t *handle, size_t suggested, uv_buf_t *buf) {
    (void)suggested;
    at_conn *c = handle->data;
    *buf       = uv_buf_init(c->net->read_buf, READ_BUFFER);
}

/**
 * Handles a frame that has arrived.
 *
 * @param f    the frame
 * @param ctx  the connection
 * @return     nonzero to stop, because the connection is closing
 */
static int on_parsed(const at_frame *f, void *ctx) {
    at_conn *c = ctx;
    if (f->type >= AT_FRAME_APP_FIRST) {
        if (c->h.on_frame) {
            c->h.on_frame(c, f, c->ctx);
        }
    } else if (f->type != AT_FRAME_PING) {
        conn_close(c, AT_CLOSE_PROTOCOL);
    }
    return c->state != OPEN;
}

/**
 * Called when bytes have arrived, or the connection has ended.
 *
 * @param stream  the connection's handle
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 */
static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
    at_conn *c = stream->data;
    if (c->state == FLUSHING && nread < 0) {
        conn_close(c, AT_CLOSE_LOCAL);
    }
    if (c->state != OPEN || nread == 0) {
        return;
    }
    if (nread < 0) {
        conn_close(c, nread == UV_EOF ? AT_CLOSE_PEER : AT_CLOSE_ERROR);
        return;
    }
    c->last_rx = uv_now(&c->net->loop);
    int r      = at_parser_feed(&c->parser, (const uint8_t *)buf->base, (size_t)nread, on_parsed, c);
    if (r == AT_PARSE_BAD) {
        conn_close(c, AT_CLOSE_PROTOCOL);
    } else if (r == AT_PARSE_NOMEM) {
        conn_close(c, AT_CLOSE_ERROR);
    }
}

/**
 * Stops reading from a peer. The silence timeout is suspended while paused.
 *
 * @param c  the connection
 */
void at_pause(at_conn *c) {
    if (c->state != OPEN) {
        return;
    }
    c->paused = 1;
    uv_read_stop((uv_stream_t *)&c->tcp);
}

/**
 * Starts reading from a peer again.
 *
 * @param c  the connection
 * @return   AT_OK or an error
 */
int at_resume(at_conn *c) {
    if (c->state != OPEN) {
        return AT_ERR_NOT_OPEN;
    }
    if (!c->paused) {
        return AT_OK;
    }
    c->paused  = 0;
    c->last_rx = uv_now(&c->net->loop);
    if (uv_read_start((uv_stream_t *)&c->tcp, on_alloc, on_read) != 0) {
        conn_close(c, AT_CLOSE_ERROR);
        return AT_ERR_IO;
    }
    return AT_OK;
}

/* ---- writing ---- */

/**
 * Called when a frame has been sent.
 *
 * @param req     the write, part of its write_op
 * @param status  negative if it failed
 */
static void on_written(uv_write_t *req, int status) {
    /* A no-op if it is already closing. */
    if (status < 0) {
        conn_close(req->handle->data, AT_CLOSE_ERROR);
    }
    free(req); /* first member of write_op */
}

/**
 * Sends a frame of any type.
 *
 * @param c     the connection
 * @param type  the frame type
 * @param id    the request ID
 * @param data  the payload
 * @param len   its length
 * @return      AT_OK or an error
 */
static int send_frame(at_conn *c, uint16_t type, uint64_t id, const void *data, size_t len) {
    if (c->state != OPEN) {
        return AT_ERR_NOT_OPEN;
    }

    size_t total = AT_FRAME_HEADER + len;
    if (uv_stream_get_write_queue_size((uv_stream_t *)&c->tcp) + total > c->net->opt.max_queue) {
        conn_close(c, AT_CLOSE_SLOW);
        return AT_ERR_SLOW;
    }

    write_op *op = malloc(sizeof *op + total);
    if (!op) {
        return AT_ERR_NOMEM;
    }
    at_frame_write_header(op->bytes, type, id, len);
    if (len) {
        memcpy(op->bytes + AT_FRAME_HEADER, data, len);
    }

    uv_buf_t buf = uv_buf_init((char *)op->bytes, (unsigned)total);
    if (uv_write(&op->req, (uv_stream_t *)&c->tcp, &buf, 1, on_written) != 0) {
        free(op);
        conn_close(c, AT_CLOSE_ERROR);
        return AT_ERR_IO;
    }
    c->last_tx = uv_now(&c->net->loop);
    /* libuv holds op until on_written frees it. */
    // cppcheck-suppress memleak
    return AT_OK;
}

/**
 * Sends a frame. The payload is copied, and no callback is called directly.
 *
 * @param c           the connection
 * @param type        the frame type
 * @param request_id  the request ID
 * @param data        the payload
 * @param len         its length
 * @return            AT_OK or an error; after AT_ERR_SLOW the connection is
 *                    closing
 */
int at_send(at_conn *c, uint16_t type, uint64_t request_id, const void *data, size_t len) {
    if (type < AT_FRAME_APP_FIRST || len > AT_FRAME_MAX_PAYLOAD) {
        return AT_ERR_INVALID;
    }
    return send_frame(c, type, request_id, data, len);
}

/* ---- opening ---- */

/**
 * Reads a numeric address: "127.0.0.1:7400" or "[::1]:7400".
 *
 * @param addr  the address
 * @param out   set to the address
 * @return      AT_OK or AT_ERR_INVALID
 */
static int parse_addr(const char *addr, struct sockaddr_storage *out) {
    const char *colon = strrchr(addr, ':');
    if (!colon || colon[1] < '0' || colon[1] > '9') {
        return AT_ERR_INVALID;
    }
    char         *end;
    unsigned long port = strtoul(colon + 1, &end, 10);
    if (*end || port > 65535) {
        return AT_ERR_INVALID;
    }

    const char *start = addr;
    size_t      len   = (size_t)(colon - addr);
    int         v6    = len >= 2 && addr[0] == '[' && colon[-1] == ']';
    if (v6) {
        start++;
        len -= 2;
    }
    char host[64];
    if (len >= sizeof host) {
        return AT_ERR_INVALID;
    }
    memcpy(host, start, len);
    host[len] = 0;

    int r = v6 ? uv_ip6_addr(host, (int)port, (struct sockaddr_in6 *)out)
               : uv_ip4_addr(host, (int)port, (struct sockaddr_in *)out);
    return r == 0 ? AT_OK : AT_ERR_INVALID;
}

/**
 * Checks whether an address is valid. It must be numeric: "127.0.0.1:7400" or
 * "[::1]:7400".
 *
 * @param addr  the address
 * @return      nonzero if it is
 */
int at_addr_valid(const char *addr) {
    struct sockaddr_storage sa;
    return parse_addr(addr, &sa) == AT_OK;
}

/**
 * Creates a connection, not connected to anything yet.
 *
 * @param net  the network
 * @param h    the callbacks, which are copied
 * @param ctx  passed to them
 * @return     the connection, or NULL
 */
static at_conn *conn_new(at_net *net, const at_handlers *h, void *ctx) {
    at_conn *c = calloc(1, sizeof *c);
    if (!c) {
        return NULL;
    }
    if (uv_tcp_init(&net->loop, &c->tcp) != 0) {
        free(c);
        return NULL;
    }
    c->tcp.data = c;
    c->net      = net;
    c->h        = *h;
    c->ctx      = ctx;
    c->state    = CONNECTING;
    c->last_rx = c->last_tx = uv_now(&net->loop);
    c->next                 = net->conns;
    if (c->next) {
        c->next->prev = c;
    }
    net->conns = c;
    net->handles++;
    return c;
}

/**
 * Starts using a connection that has been established. On failure the caller
 * decides how to close it.
 *
 * @param c  the connection
 * @return   nonzero on success
 */
static int conn_start(at_conn *c) {
    uv_tcp_nodelay(&c->tcp, 1);
    if (uv_read_start((uv_stream_t *)&c->tcp, on_alloc, on_read) != 0) {
        return 0;
    }
    c->state   = OPEN;
    c->last_rx = c->last_tx = uv_now(&c->net->loop);
    return 1;
}

/**
 * Called when a dial has succeeded or failed.
 *
 * @param req     the connect request
 * @param status  negative if it failed
 */
static void on_connected(uv_connect_t *req, int status) {
    at_conn *c = req->handle->data;
    if (c->state == CLOSING) {
        return;
    }
    if (status < 0 || !conn_start(c)) {
        conn_close(c, AT_CLOSE_CONNECT_FAILED);
        return;
    }
    if (c->h.on_open) {
        c->h.on_open(c, c->ctx);
    }
}

/**
 * Reads the address to dial or listen on, unless the network is stopping.
 *
 * @param net   the network
 * @param addr  the address
 * @param out   set to the address
 * @return      AT_OK or an error
 */
static int check_addr(const at_net *net, const char *addr, struct sockaddr_storage *out) {
    return net->stopping ? AT_ERR_NOT_OPEN : parse_addr(addr, out);
}

/**
 * Connects to an address. If this returns an error, no callback is called;
 * otherwise on_close is called if the dial fails.
 *
 * @param net   the network
 * @param addr  the address
 * @param h     the callbacks, which are copied
 * @param ctx   passed to them
 * @return      AT_OK or an error
 */
int at_dial(at_net *net, const char *addr, const at_handlers *h, void *ctx) {
    struct sockaddr_storage sa;
    int                     r = check_addr(net, addr, &sa);
    if (r != AT_OK) {
        return r;
    }
    at_conn *c = conn_new(net, h, ctx);
    if (!c) {
        return AT_ERR_NOMEM;
    }
    if (uv_tcp_connect(&c->connect_req, &c->tcp, (const struct sockaddr *)&sa, on_connected) != 0) {
        c->silent = 1;
        conn_close(c, AT_CLOSE_CONNECT_FAILED);
        return AT_ERR_IO;
    }
    return AT_OK;
}

/**
 * Called when a peer wants to connect.
 *
 * @param server  the listener's handle
 * @param status  negative if it failed
 */
static void on_connection(uv_stream_t *server, int status) {
    listener *l = server->data;
    if (status < 0 || l->net->stopping) {
        return;
    }
    at_conn *c = conn_new(l->net, &l->h, l->ctx);
    if (!c) {
        return;
    }
    if (uv_accept(server, (uv_stream_t *)&c->tcp) != 0 || !conn_start(c)) {
        c->silent = 1;
        conn_close(c, AT_CLOSE_ERROR);
        return;
    }
    if (c->h.on_open) {
        c->h.on_open(c, c->ctx);
    }
}

/**
 * Called when libuv has closed a listener.
 *
 * @param handle  the listener's handle
 */
static void on_listener_closed(uv_handle_t *handle) {
    listener *l = handle->data;
    if (l->prev) {
        l->prev->next = l->next;
    } else {
        l->net->listeners = l->next;
    }
    if (l->next) {
        l->next->prev = l->prev;
    }
    l->net->handles--;
    free(l);
}

/**
 * Starts accepting connections on an address.
 *
 * @param net   the network
 * @param addr  the address
 * @param h     the callbacks, which are copied
 * @param ctx   passed to them
 * @return      AT_OK or an error
 */
int at_listen(at_net *net, const char *addr, const at_handlers *h, void *ctx) {
    struct sockaddr_storage sa;
    int                     r = check_addr(net, addr, &sa);
    if (r != AT_OK) {
        return r;
    }
    listener *l = calloc(1, sizeof *l);
    if (!l) {
        return AT_ERR_NOMEM;
    }
    if (uv_tcp_init(&net->loop, &l->tcp) != 0) {
        free(l);
        return AT_ERR_IO;
    }
    l->tcp.data = l;
    l->net      = net;
    l->h        = *h;
    l->ctx      = ctx;
    l->next     = net->listeners;
    if (l->next) {
        l->next->prev = l;
    }
    net->listeners = l;
    net->handles++;

    if (uv_tcp_bind(&l->tcp, (const struct sockaddr *)&sa, 0) != 0 || uv_listen((uv_stream_t *)&l->tcp, BACKLOG, on_connection) != 0) {
        uv_close((uv_handle_t *)&l->tcp, on_listener_closed);
        return AT_ERR_IO;
    }
    return AT_OK;
}

/**
 * Attaches the application's own data to a connection.
 *
 * @param c     the connection
 * @param data  the data
 */
void at_conn_set_data(at_conn *c, void *data) {
    c->data = data;
}

/**
 * Returns the application's own data.
 *
 * @param c  the connection
 * @return   the data, or NULL
 */
void *at_conn_data(const at_conn *c) {
    return c->data;
}

/* ---- keepalive ---- */

/**
 * Looks after all connections from time to time: pings, timeouts and
 * deadlines.
 *
 * @param timer  the timer
 */
static void on_sweep(uv_timer_t *timer) {
    at_net  *net     = timer->data;
    uint64_t now     = uv_now(&net->loop);
    uint32_t timeout = net->opt.timeout_ms;
    /* If our own loop stalled, or the machine slept, the silence may be our
     * fault: give every peer a fresh timeout. */
    int stalled     = timeout && now - net->last_sweep > timeout / 2;
    net->last_sweep = now;

    /* conn_close and send_frame never unlink synchronously. */
    for (at_conn *c = net->conns; c; c = c->next) {
        if (c->state == CLOSING) {
            continue;
        }
        if (stalled) {
            c->last_rx = now;
        }
        if (c->deadline && !stalled && now >= c->deadline) {
            conn_close(c, c->state == FLUSHING ? AT_CLOSE_LOCAL : AT_CLOSE_TIMEOUT);
        } else if (timeout && !c->paused && now - c->last_rx >= timeout) {
            conn_close(c, c->state == CONNECTING ? AT_CLOSE_CONNECT_FAILED : AT_CLOSE_TIMEOUT);
        } else if (net->opt.ping_ms && c->state == OPEN && now - c->last_tx >= net->opt.ping_ms) {
            send_frame(c, AT_FRAME_PING, 0, NULL, 0);
        }
    }
}

/**
 * Called when libuv has closed the sweep timer.
 *
 * @param handle  the timer's handle
 */
static void on_sweep_closed(uv_handle_t *handle) {
    at_net *net = handle->data;
    net->handles--;
}

/* ---- lifecycle ---- */

/**
 * Chooses how often to look after the connections.
 *
 * @param o  the options
 * @return   milliseconds
 */
static uint64_t sweep_interval(const at_net_options *o) {
    uint64_t ms = 1000;
    if (o->ping_ms && o->ping_ms / 4 < ms) {
        ms = o->ping_ms / 4;
    }
    if (o->timeout_ms && o->timeout_ms / 4 < ms) {
        ms = o->timeout_ms / 4;
    }
    return ms < 10 ? 10 : ms;
}

/**
 * Creates a network with its own event loop.
 *
 * @param options  the options, or NULL for the defaults
 * @return         the network, or NULL
 */
at_net *at_net_create(const at_net_options *options) {
    at_net *net = calloc(1, sizeof *net);
    if (!net) {
        return NULL;
    }
    net->opt = options ? *options : at_net_defaults();
    if (uv_loop_init(&net->loop) != 0) {
        free(net);
        return NULL;
    }
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); /* a vanished peer must not kill the process */
#endif
    net->sweep_ms   = sweep_interval(&net->opt);
    net->last_sweep = uv_now(&net->loop);
    uv_timer_init(&net->loop, &net->sweep);
    net->sweep.data = net;
    uv_timer_start(&net->sweep, on_sweep, net->sweep_ms, net->sweep_ms);
    uv_unref((uv_handle_t *)&net->sweep); /* does not keep the loop alive alone */
    net->handles++;
    return net;
}

/**
 * Returns the libuv loop, for adding your own timers and handles.
 *
 * @param net  the network
 * @return     the loop
 */
struct uv_loop_s *at_net_loop(at_net *net) {
    return &net->loop;
}

/**
 * Runs the loop until at_net_stop is called.
 *
 * @param net  the network
 */
void at_net_run(at_net *net) {
    uv_run(&net->loop, UV_RUN_DEFAULT);
}

/**
 * Closes every connection and listener, and makes at_net_run return.
 *
 * @param net  the network
 */
void at_net_stop(at_net *net) {
    if (net->stopping) {
        return;
    }
    net->stopping = 1;
    for (at_conn *c = net->conns; c; c = c->next) {
        conn_close(c, AT_CLOSE_SHUTDOWN);
    }
    for (listener *l = net->listeners; l; l = l->next) {
        if (!uv_is_closing((uv_handle_t *)&l->tcp)) {
            uv_close((uv_handle_t *)&l->tcp, on_listener_closed);
        }
    }
    uv_close((uv_handle_t *)&net->sweep, on_sweep_closed);
    uv_stop(&net->loop);
}

/**
 * Stops, waits for every on_close, then frees the network. Close your own
 * libuv handles first. Must not be called from a callback.
 *
 * @param net  the network, or NULL
 */
void at_net_destroy(at_net *net) {
    if (!net) {
        return;
    }
    at_net_stop(net);
    while (net->handles > 0) {
        uv_run(&net->loop, UV_RUN_ONCE);
    }
    /* Let the caller's own closing handles finish. */
    while (uv_loop_close(&net->loop) == UV_EBUSY) {
        uv_run(&net->loop, UV_RUN_NOWAIT);
    }
    free(net);
}

/**
 * Chooses how long to wait before reconnecting: random between 0 and a cap
 * that doubles on each call.
 *
 * @param b       the backoff
 * @param random  a random number
 * @return        milliseconds
 */
uint32_t at_backoff_next(at_backoff *b, uint32_t random) {
    uint32_t delay = random % (b->cap_ms + 1);
    b->cap_ms      = b->cap_ms > b->max_ms / 2 ? b->max_ms : b->cap_ms * 2;
    return delay;
}
