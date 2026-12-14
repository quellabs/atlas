#include "atlas/net.h"
#include "core/util.h"
#include "net/frame.h"
#include "net/tls.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define BACKLOG      1024
#define READ_BUFFER  65536
#define FLUSH_MS     2000
#define HANDSHAKE_MS 5000
#define CONNECT_MS   3000
#define PLAIN_BUFFER 16384 /* a TLS record */

enum conn_state {
    CONNECTING,
    HANDSHAKING, /* TLS */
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
    at_tls_session *tls; /* or NULL */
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
    char     read_buf[READ_BUFFER];
    uint8_t  plain_buf[PLAIN_BUFFER]; /* after decryption */
    uint64_t last_warning;
};

typedef struct {
    uv_write_t req;
    uint8_t   *data;
} write_op;

/**
 * Names the reason a connection closed.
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
        "insecure",
    };
    return reason >= 0 && reason < AT_CLOSE_REASONS ? names[reason] : "unknown";
}

/**
 * Returns the default options: ping after 5 seconds, close after 15 seconds
 * of silence or 8 MiB of unsent data.
 * @return  the options
 */
at_net_options at_net_defaults(void) {
    at_net_options o = { 5000, 15000, 8u * 1024u * 1024u, NULL };
    return o;
}

/* ---- closing ---- */

/**
 * Called when libuv has closed a connection: tells the application and frees
 * it.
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
    at_tls_close(c->tls);
    if (!c->silent && c->h.on_close) {
        c->h.on_close(c, c->reason, c->ctx);
    }
    free(c);
}

/**
 * Starts closing a connection. Does nothing if it is already closing.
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
 * @param c  the connection
 */
void at_close(at_conn *c) {
    conn_close(c, AT_CLOSE_LOCAL);
}

/**
 * Called when the queued frames have been sent. On success it waits for the
 * peer to close: closing first could discard data it has not read yet. The
 * deadline bounds the wait.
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
 * @param c   the connection
 * @param ms  how long it has, in milliseconds; 0 cancels the deadline
 */
void at_set_deadline(at_conn *c, uint32_t ms) {
    c->deadline = ms ? uv_now(&c->net->loop) + ms : 0;
}

/**
 * Lowers the largest payload accepted from a peer.
 * @param c    the connection
 * @param max  in bytes
 */
void at_set_max_payload(at_conn *c, uint32_t max) {
    c->parser.max = max;
}

/* ---- reading ---- */

/**
 * Gives libuv the shared buffer to read into.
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
 * Handles bytes from a peer, after decryption if any.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void receive(at_conn *c, const uint8_t *data, size_t n) {
    int r = at_parser_feed(&c->parser, data, n, on_parsed, c);
    if (r == AT_PARSE_BAD) {
        conn_close(c, AT_CLOSE_PROTOCOL);
    } else if (r == AT_PARSE_NOMEM) {
        conn_close(c, AT_CLOSE_ERROR);
    }
}

/* ---- TLS ---- */

static void send_bytes(at_conn *c, uint8_t *data, size_t n);

/**
 * Tells our own address on a connection.
 * @param c     the connection
 * @param out   set to the address, without a port; "" if it is not known
 * @param size  room in out
 */
void at_conn_own_addr(const at_conn *c, char *out, size_t size) {
    struct sockaddr_storage sa;
    int                     len = sizeof sa;
    if (uv_tcp_getsockname(&c->tcp, (struct sockaddr *)&sa, &len) != 0 || uv_ip_name((const struct sockaddr *)&sa, out, size) != 0) {
        *out = '\0';
    }
}

/**
 * Tells the address of the other end.
 * @param c     the connection
 * @param out   set to the address, without a port
 * @param size  room in out
 */
void at_conn_peer_addr(const at_conn *c, char *out, size_t size) {
    struct sockaddr_storage sa;
    int                     len = sizeof sa;
    if (uv_tcp_getpeername(&c->tcp, (struct sockaddr *)&sa, &len) != 0 || uv_ip_name((const struct sockaddr *)&sa, out, size) != 0) {
        snprintf(out, size, "someone");
    }
}

/**
 * Closes a connection that could not be made secure. The log says why, at most
 * once a second: anyone can make us log this.
 * @param c    the connection
 * @param why  the reason
 */
static void conn_insecure(at_conn *c, const char *why) {
    uint64_t now = uv_now(&c->net->loop);
    if (now - c->net->last_warning >= 1000) {
        char host[64];
        at_conn_peer_addr(c, host, sizeof host);
        at_log("no secure connection with %s: %s", host, why);
        c->net->last_warning = now;
    }
    conn_close(c, AT_CLOSE_INSECURE);
}

/**
 * Sends what TLS has to send.
 * @param c  the connection
 */
static void flush_tls(at_conn *c) {
    size_t   n;
    uint8_t *data = at_tls_take(c->tls, &n);
    if (data && c->state != CLOSING) {
        send_bytes(c, data, n);
    } else {
        free(data);
    }
}

/**
 * Starts using a connection, which is secure now if it has to be.
 * @param c  the connection
 */
static void conn_open(at_conn *c) {
    c->state    = OPEN;
    c->silent   = 0;
    c->deadline = 0;
    if (c->h.on_open) {
        c->h.on_open(c, c->ctx);
    }
}

/**
 * Continues the TLS handshake.
 * @param c  the connection
 */
static void handshake(at_conn *c) {
    int r = at_tls_handshake(c->tls);
    flush_tls(c);
    if (c->state != HANDSHAKING) {
        return;
    }
    if (r < 0) {
        conn_insecure(c, at_tls_error(c->tls));
    } else if (r > 0) {
        conn_open(c);
    }
}

/**
 * Handles encrypted bytes from a peer.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void receive_tls(at_conn *c, const uint8_t *data, size_t n) {
    at_tls_feed(c->tls, data, n);
    if (c->state == HANDSHAKING) {
        handshake(c);
    }

    uint8_t *plain = c->net->plain_buf;
    while (c->state == OPEN) {
        int r = at_tls_read(c->tls, plain, PLAIN_BUFFER);
        if (r == AT_TLS_FAIL) {
            conn_insecure(c, at_tls_error(c->tls));
        } else if (r == AT_TLS_END) {
            conn_close(c, AT_CLOSE_PEER);
        }

        /* Without plain text, it waits for more bytes. */
        if (r <= 0) {
            break;
        }
        receive(c, plain, (size_t)r);
    }
    flush_tls(c);
}

/**
 * Tells the role in the peer's certificate.
 * @param c  the connection
 * @return   the role, or NULL without TLS
 */
const char *at_conn_peer_role(const at_conn *c) {
    return c->tls ? at_tls_peer_role(c->tls) : NULL;
}

/**
 * Tells the ID in the peer's certificate.
 * @param c  the connection
 * @return   the ID, or NULL without TLS
 */
const char *at_conn_peer_id(const at_conn *c) {
    return c->tls ? at_tls_peer_id(c->tls) : NULL;
}

/**
 * Tells when the peer's certificate was made.
 * @param c  the connection
 * @return   the time, in seconds since 1970, or 0 without TLS
 */
uint64_t at_conn_peer_made(const at_conn *c) {
    return c->tls ? at_tls_peer_made(c->tls) : 0;
}

/**
 * Called when bytes have arrived, or the connection has ended.
 * @param stream  the connection's handle
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 */
static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
    at_conn *c = stream->data;

    /* A connection that is flushing waits for the peer to close, and reads
     * nothing else. */
    if (c->state == FLUSHING && nread < 0) {
        conn_close(c, AT_CLOSE_LOCAL);
    }
    if ((c->state != OPEN && c->state != HANDSHAKING) || nread == 0) {
        return;
    }

    /* The peer has closed the connection, or it failed. */
    if (nread < 0 && c->state == HANDSHAKING) {
        conn_insecure(c, "the other side closed the connection; perhaps it does not use TLS");
        return;
    }
    if (nread < 0) {
        conn_close(c, nread == UV_EOF ? AT_CLOSE_PEER : AT_CLOSE_ERROR);
        return;
    }

    c->last_rx = uv_now(&c->net->loop);
    if (c->tls) {
        receive_tls(c, (const uint8_t *)buf->base, (size_t)nread);
    } else {
        receive(c, (const uint8_t *)buf->base, (size_t)nread);
    }
}

/**
 * Stops reading from a peer. The silence timeout is suspended while paused.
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

    /* The silence while we were not reading was our own doing. */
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
 * @param req     the write, part of its write_op
 * @param status  negative if it failed
 */
static void on_written(uv_write_t *req, int status) {
    write_op *op = (write_op *)req; /* its first member */
    if (status < 0) {
        conn_close(req->handle->data, AT_CLOSE_ERROR); /* unless it is closing already */
    }
    free(op->data);
    free(op);
}

/**
 * Sends bytes. If that fails the connection closes.
 * @param c     the connection
 * @param data  the bytes, which will be freed
 * @param n     how many
 */
static void send_bytes(at_conn *c, uint8_t *data, size_t n) {
    write_op *op  = at_xcalloc(1, sizeof *op);
    uv_buf_t  buf = uv_buf_init((char *)data, (unsigned)n);
    op->data      = data;
    if (uv_write(&op->req, (uv_stream_t *)&c->tcp, &buf, 1, on_written) != 0) {
        free(data);
        free(op);
        conn_close(c, AT_CLOSE_ERROR);
    }
    /* Otherwise libuv holds op until on_written frees it. */
}

/**
 * Sends a frame of any type.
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

    uint8_t *bytes = malloc(total);
    if (!bytes) {
        return AT_ERR_NOMEM;
    }
    at_frame_write_header(bytes, type, id, len);
    if (len) {
        memcpy(bytes + AT_FRAME_HEADER, data, len);
    }

    /* With TLS, what is sent is what encrypting the frame makes. */
    if (!c->tls) {
        send_bytes(c, bytes, total);
    } else {
        int r = at_tls_write(c->tls, bytes, total);
        free(bytes);
        if (r < 0) {
            conn_insecure(c, at_tls_error(c->tls));
        } else {
            flush_tls(c);
        }
    }

    c->last_tx = uv_now(&c->net->loop);
    return c->state == OPEN ? AT_OK : AT_ERR_IO;
}

/**
 * Sends a frame. The payload is copied, and no callback is called directly.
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
 * @param addr  the address
 * @param out   set to the address
 * @return      AT_OK or AT_ERR_INVALID
 */
int at_addr_parse(const char *addr, struct sockaddr_storage *out) {
    const char *colon = strrchr(addr, ':');
    if (!colon || colon[1] < '0' || colon[1] > '9') {
        return AT_ERR_INVALID;
    }
    char         *end;
    unsigned long port = strtoul(colon + 1, &end, 10);
    if (*end || port > 65535) {
        return AT_ERR_INVALID;
    }

    /* An IPv6 address is in brackets. */
    const char *start = addr;
    size_t      len   = (size_t)(colon - addr);
    int         v6    = len >= 2 && addr[0] == '[' && colon[-1] == ']';
    if (v6) {
        start++;
        len -= 2;
    }

    /* libuv wants the host on its own, ending in a zero. */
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
 * @param addr  the address
 * @return      nonzero if it is
 */
int at_addr_valid(const char *addr) {
    struct sockaddr_storage sa;
    return at_addr_parse(addr, &sa) == AT_OK;
}

/**
 * Checks whether an address is one of this machine that others cannot use.
 * @param sa  the address
 * @return    nonzero if it is
 */
int at_addr_loopback(const struct sockaddr_storage *sa) {
    if (sa->ss_family == AF_INET) {
        const uint8_t *ip = (const uint8_t *)&((const struct sockaddr_in *)sa)->sin_addr;
        return ip[0] == 127;
    }
    static const uint8_t one[16] = { [15] = 1 }; /* ::1 */
    return memcmp(&((const struct sockaddr_in6 *)sa)->sin6_addr, one, sizeof one) == 0;
}

/**
 * Checks whether an address stands for every address of this machine, as one
 * listens on: valid to listen on, but not an address to connect to.
 * @param addr  the address
 * @return      nonzero if it does
 */
int at_addr_anywhere(const char *addr) {
    struct sockaddr_storage sa;
    static const uint8_t    any[16] = { 0 }; /* :: */
    if (at_addr_parse(addr, &sa) != AT_OK) {
        return 0;
    }
    if (sa.ss_family == AF_INET) {
        return ((const struct sockaddr_in *)&sa)->sin_addr.s_addr == 0;
    }
    return memcmp(&((const struct sockaddr_in6 *)&sa)->sin6_addr, any, sizeof any) == 0;
}

/**
 * Checks that others can reach a server at the address that it tells them,
 * given where it listens. They need not be the same, as behind NAT, but one
 * that listens on this machine only cannot be reached from elsewhere.
 * @param listen     where it listens
 * @param advertise  where it says it is reached; or NULL: where it listens
 * @return           NULL, or what is wrong
 */
const char *at_addr_advertised(const char *listen, const char *advertise) {
    struct sockaddr_storage at, to;
    if (at_addr_parse(listen, &at) != AT_OK) {
        return "where it listens is not a valid address";
    }
    if (!advertise) {
        return at_addr_anywhere(listen) ? "it listens on every address of the machine, so it has to say which one others reach it at" : NULL;
    }

    if (at_addr_parse(advertise, &to) != AT_OK || at_addr_anywhere(advertise)) {
        return "where it says it is reached is not an address that others can connect to";
    }
    if (at_addr_loopback(&at) && !at_addr_loopback(&to)) {
        return "it listens on this machine only, so it cannot be reached from elsewhere";
    }
    return NULL;
}

/**
 * Checks whether an address is valid, and whether it may be used: without
 * certificates only those on this machine may.
 * @param net   the network
 * @param addr  the address
 * @return      nonzero if so
 */
int at_addr_allowed(const at_net *net, const char *addr) {
    struct sockaddr_storage sa;
    return at_addr_parse(addr, &sa) == AT_OK && (net->opt.tls || at_addr_loopback(&sa));
}

/**
 * Creates a connection, not connected to anything yet.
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

    /* It goes first in the list of connections. */
    c->next = net->conns;
    if (c->next) {
        c->next->prev = c;
    }
    net->conns = c;
    net->handles++;
    return c;
}

/**
 * Handles a connection that has been established: opens it, or makes it
 * secure first. On failure the caller decides how to close it.
 * @param c       the connection
 * @param server  nonzero for the end that accepted it
 * @return        nonzero on success
 */
static int conn_start(at_conn *c, int server) {
    uv_tcp_nodelay(&c->tcp, 1);
    if (uv_read_start((uv_stream_t *)&c->tcp, on_alloc, on_read) != 0) {
        return 0;
    }

    /* Without TLS it is open at once. */
    c->last_rx = c->last_tx = uv_now(&c->net->loop);
    c->deadline             = 0;
    if (!c->net->opt.tls) {
        conn_open(c);
        return 1;
    }

    c->tls = at_tls_open(c->net->opt.tls, server);
    if (!c->tls) {
        return 0;
    }

    /* The handshake has HANDSHAKE_MS; the client starts it. */
    c->state  = HANDSHAKING;
    c->silent = server; /* the application does not know of it yet */
    at_set_deadline(c, HANDSHAKE_MS);
    if (!server) {
        handshake(c);
    }
    return 1;
}

/**
 * Called when a dial has succeeded or failed.
 * @param req     the connect request
 * @param status  negative if it failed
 */
static void on_connected(uv_connect_t *req, int status) {
    at_conn *c = req->handle->data;
    if (c->state == CLOSING) {
        return;
    }
    if (status < 0 || !conn_start(c, 0)) {
        conn_close(c, AT_CLOSE_CONNECT_FAILED);
    }
}

/**
 * Reads the address to dial or listen on, unless the network is stopping.
 * @param net   the network
 * @param addr  the address
 * @param out   set to the address
 * @return      AT_OK or an error
 */
static int check_addr(const at_net *net, const char *addr, struct sockaddr_storage *out) {
    if (net->stopping) {
        return AT_ERR_NOT_OPEN;
    }
    if (at_addr_parse(addr, out) != AT_OK) {
        return AT_ERR_INVALID;
    }
    return at_addr_allowed(net, addr) ? AT_OK : AT_ERR_INSECURE;
}

/**
 * Connects to an address. If this returns an error, no callback is called;
 * otherwise on_close is called if the dial fails.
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

    /* The caller hears of a failure here from what this returns, not from
     * on_close. */
    at_set_deadline(c, CONNECT_MS);
    if (uv_tcp_connect(&c->connect_req, &c->tcp, (const struct sockaddr *)&sa, on_connected) != 0) {
        c->silent = 1;
        conn_close(c, AT_CLOSE_CONNECT_FAILED);
        return AT_ERR_IO;
    }
    return AT_OK;
}

/**
 * Called when a peer wants to connect.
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

    /* The application never heard of a connection that fails here. */
    if (uv_accept(server, (uv_stream_t *)&c->tcp) != 0 || !conn_start(c, 1)) {
        c->silent = 1;
        conn_close(c, AT_CLOSE_ERROR);
    }
}

/**
 * Called when libuv has closed a listener.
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

    /* It goes first in the list of listeners. */
    l->next = net->listeners;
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
 * @param c     the connection
 * @param data  the data
 */
void at_conn_set_data(at_conn *c, void *data) {
    c->data = data;
}

/**
 * Returns the application's own data.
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

        /* What has run out closes it, except after a stall; a peer that has
         * not heard from us for a while gets a ping. */
        if (c->deadline && !stalled && now >= c->deadline) {
            conn_close(c, c->state == FLUSHING ? AT_CLOSE_LOCAL : c->state == CONNECTING ? AT_CLOSE_CONNECT_FAILED
                                                                                         : AT_CLOSE_TIMEOUT);
        } else if (timeout && !c->paused && now - c->last_rx >= timeout) {
            conn_close(c, c->state < OPEN ? AT_CLOSE_CONNECT_FAILED : AT_CLOSE_TIMEOUT);
        } else if (net->opt.ping_ms && c->state == OPEN && now - c->last_tx >= net->opt.ping_ms) {
            send_frame(c, AT_FRAME_PING, 0, NULL, 0);
        }
    }
}

/**
 * Called when libuv has closed the sweep timer.
 * @param handle  the timer's handle
 */
static void on_sweep_closed(uv_handle_t *handle) {
    at_net *net = handle->data;
    net->handles--;
}

/* ---- lifecycle ---- */

/**
 * Chooses how often to look after the connections.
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

    /* The sweep looks after the connections from time to time. */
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
 * Returns our certificates.
 * @param net  the network
 * @return     the certificates, or NULL
 */
at_tls *at_net_tls(const at_net *net) {
    return net->opt.tls;
}

/**
 * Tells which cluster we are of: the one that our CA names, or without
 * certificates "atlas".
 * @param net  the network
 * @return     the name of the cluster
 */
const char *at_net_cluster(const at_net *net) {
    return net->opt.tls ? at_tls_cluster(net->opt.tls) : "atlas";
}

/**
 * Returns the libuv loop, for adding your own timers and handles.
 * @param net  the network
 * @return     the loop
 */
struct uv_loop_s *at_net_loop(at_net *net) {
    return &net->loop;
}

/**
 * Runs the loop until at_net_stop is called.
 * @param net  the network
 */
void at_net_run(at_net *net) {
    uv_run(&net->loop, UV_RUN_DEFAULT);
}

/**
 * Closes every connection and listener, and makes at_net_run return.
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
        if (uv_is_closing((uv_handle_t *)&l->tcp)) {
            continue;
        }
        uv_close((uv_handle_t *)&l->tcp, on_listener_closed);
    }
    uv_close((uv_handle_t *)&net->sweep, on_sweep_closed);
    uv_stop(&net->loop);
}

/**
 * Stops, waits for every on_close, then frees the network. Close your own
 * libuv handles first. Must not be called from a callback.
 * @param net  the network, or NULL
 */
void at_net_destroy(at_net *net) {
    if (!net) {
        return;
    }
    /* Once libuv has closed all of our handles, every on_close has been
     * called. */
    at_net_stop(net);
    while (net->handles > 0) {
        uv_run(&net->loop, UV_RUN_ONCE);
    }

    /* Let the caller's own closing handles finish. */
    while (uv_loop_close(&net->loop) == UV_EBUSY) {
        uv_run(&net->loop, UV_RUN_NOWAIT);
    }
    at_tls_free(net->opt.tls);
    free(net);
}

/**
 * Chooses how long to wait before reconnecting: random between 0 and a cap
 * that doubles on each call.
 * @param b       the backoff
 * @param random  a random number
 * @return        milliseconds
 */
uint32_t at_backoff_next(at_backoff *b, uint32_t random) {
    uint32_t delay = random % (b->cap_ms + 1);
    b->cap_ms      = b->cap_ms > b->max_ms / 2 ? b->max_ms : b->cap_ms * 2;
    return delay;
}
