#include "web/httpc.h"

#include "atlas/net.h"
#include "core/util.h"
#include "net/tls.h"

#include <llhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define BUFFER         16384
#define ATLAS_NAME_MAX 16 /* of a header that matters: only Location does */

struct at_httpc {
    uv_tcp_t          tcp;
    uv_connect_t      connect;
    at_httpc_handlers h;
    void             *ctx;
    at_tls           *certs;
    at_tls_session   *tls;
    char              name[256]; /* of the server: in Host, and in its certificate */
    int               secure;    /* the handshake is done; below 0 if it failed */
    int               ready;     /* requests can go */
    int               closing;   /* no more calls to the handlers */

    llhttp_t parser;
    char     header[ATLAS_NAME_MAX];
    size_t   header_len;
    char     location[AT_ADDR_MAX + 64];
    at_buf   waiting; /* what is to be sent once the connection is ready */
    char     in[BUFFER];
};

/* Bytes being sent. */
typedef struct {
    uv_write_t req;
    at_httpc  *c;
    uint8_t   *data;
} sending;

/* ---- closing ---- */

/**
 * Frees a connection once its socket is closed.
 * @param h  the socket
 */
static void on_closed(uv_handle_t *h) {
    at_httpc *c = h->data;
    at_tls_close(c->tls);
    at_buf_free(&c->waiting);
    free(c);
}

/**
 * Closes a connection without a word to its owner.
 * @param c  the connection
 */
void at_httpc_close(at_httpc *c) {
    if (c->closing) {
        return;
    }
    c->closing = 1;
    uv_close((uv_handle_t *)&c->tcp, on_closed);
}

/**
 * Closes a connection that failed, and tells its owner why.
 * @param c    the connection
 * @param why  what happened
 */
static void fail(at_httpc *c, const char *why) {
    if (c->closing) {
        return;
    }
    c->h.on_gone(c, why, c->ctx);
    at_httpc_close(c);
}

/* ---- sending ---- */

/**
 * Called when bytes have been sent, or could not be.
 * @param req     the request
 * @param status  0, or an error
 */
static void on_sent(uv_write_t *req, int status) {
    sending *w = req->data;
    if (status < 0) {
        fail(w->c, "the connection was lost");
    }
    free(w->data);
    free(w);
}

/**
 * Sends bytes as they are.
 * @param c     the connection
 * @param data  the bytes, which are freed
 * @param n     how many
 */
static void send_raw(at_httpc *c, uint8_t *data, size_t n) {
    sending *w  = at_xcalloc(1, sizeof *w);
    uv_buf_t b  = uv_buf_init((char *)data, (unsigned)n);
    w->c        = c;
    w->data     = data;
    w->req.data = w;

    /* What cannot go fails as what was lost on the way. */
    int r = c->closing ? UV_ECANCELED : uv_write(&w->req, (uv_stream_t *)&c->tcp, &b, 1, on_sent);
    if (r != 0) {
        on_sent(&w->req, r);
    }
}

/**
 * Sends what TLS has to send.
 * @param c  the connection
 */
static void send_tls(at_httpc *c) {
    size_t   n;
    uint8_t *data = at_tls_take(c->tls, &n);
    if (data) {
        send_raw(c, data, n);
    }
}

/**
 * Sends what waits, once the connection is ready for it.
 * @param c  the connection
 */
static void flush(at_httpc *c) {
    if (!c->ready || !c->waiting.len || c->closing) {
        return;
    }
    if (!c->tls) {
        send_raw(c, c->waiting.data, c->waiting.len);
        memset(&c->waiting, 0, sizeof c->waiting); /* send_raw frees it */
        return;
    }

    if (at_tls_write(c->tls, c->waiting.data, c->waiting.len) < 0) {
        fail(c, "TLS failed");
        return;
    }
    at_buf_free(&c->waiting);
    send_tls(c);
}

/**
 * Sends a request, with a body of JSON.
 * @param c        the connection
 * @param method   such as "POST"
 * @param path     what to ask, such as "/api/v1/manager"
 * @param headers  more headers, each ending in "\r\n"; or ""
 * @param body     the JSON
 * @param len      its length
 */
void at_httpc_send(at_httpc *c, const char *method, const char *path, const char *headers, const void *body, size_t len) {
    at_httpc_send_as(c, method, path, "application/json", headers, body, len);
}

/**
 * Sends a request, with a body of some type.
 * @param c        the connection
 * @param method   such as "POST"
 * @param path     what to ask, such as "/"
 * @param type     the body's Content-Type
 * @param headers  more headers, each ending in "\r\n"; or ""
 * @param body     the body
 * @param len      its length
 */
void at_httpc_send_as(at_httpc *c, const char *method, const char *path, const char *type, const char *headers, const void *body, size_t len) {
    char head[8192]; /* a header may hold a certificate */
    int  n = snprintf(head, sizeof head, "%s %s HTTP/1.1\r\nHost: %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s\r\n", method, path, c->name, type, len, headers);
    if (n < 0 || (size_t)n >= sizeof head) {
        fail(c, "the request is too large");
        return;
    }
    at_buf_add(&c->waiting, head, (size_t)n);
    at_buf_add(&c->waiting, body, len);
    flush(c);
}

/* ---- receiving ---- */

/**
 * Starts reading an answer.
 * @param p  the parser
 * @return   0
 */
static int on_begin(llhttp_t *p) {
    at_httpc *c    = p->data;
    c->location[0] = '\0';
    c->header_len  = 0;
    return 0;
}

/**
 * Reads part of the name of a header.
 * @param p   the parser
 * @param at  the part
 * @param n   its length
 * @return    0
 */
static int on_field(llhttp_t *p, const char *at, size_t n) {
    at_httpc *c = p->data;
    if (c->header_len + n < sizeof c->header) {
        memcpy(c->header + c->header_len, at, n);
    }
    c->header_len += n;
    return 0;
}

/**
 * Reads part of the value of a header: only Location's is kept.
 * @param p   the parser
 * @param at  the part
 * @param n   its length
 * @return    0
 */
static int on_value(llhttp_t *p, const char *at, size_t n) {
    at_httpc *c     = p->data;
    size_t    have  = strlen(c->location);
    int       is_it = c->header_len == 8 && strncasecmp(c->header, "location", 8) == 0;
    if (is_it && have + n < sizeof c->location) {
        memcpy(c->location + have, at, n);
        c->location[have + n] = '\0';
    }
    return 0;
}

/**
 * Called after the value of a header: the next one starts anew.
 * @param p  the parser
 * @return   0
 */
static int on_value_end(llhttp_t *p) {
    at_httpc *c   = p->data;
    c->header_len = 0;
    return 0;
}

/**
 * Tells the owner how the answer begins.
 * @param p  the parser
 * @return   0
 */
static int on_head_end(llhttp_t *p) {
    at_httpc *c = p->data;
    c->h.on_head(c, llhttp_get_status_code(p), c->location, c->ctx);
    return 0;
}

/**
 * Hands on part of the body of the answer: of a stream, decoded.
 * @param p   the parser
 * @param at  the part
 * @param n   its length
 * @return    0, or an error once the connection is closed
 */
static int on_body(llhttp_t *p, const char *at, size_t n) {
    at_httpc *c = p->data;
    if (c->closing) {
        return HPE_USER;
    }
    c->h.on_body(c, at, n, c->ctx);
    return 0;
}

/**
 * Tells the owner that the answer is complete.
 * @param p  the parser
 * @return   0
 */
static int on_end(llhttp_t *p) {
    at_httpc *c = p->data;
    if (!c->closing) {
        c->h.on_end(c, c->ctx);
    }
    return 0;
}

/**
 * Handles bytes of answers.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void parse(at_httpc *c, const char *data, size_t n) {
    llhttp_errno_t e = llhttp_execute(&c->parser, data, n);
    if (e != HPE_OK && !c->closing) {
        fail(c, "the answer is not valid HTTP");
    }
}

/**
 * Handles encrypted bytes: first of the handshake, then of answers.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void decrypt(at_httpc *c, const char *data, size_t n) {
    uint8_t text[BUFFER];
    at_tls_feed(c->tls, (const uint8_t *)data, n);
    if (!c->secure) {
        c->secure = at_tls_handshake(c->tls);
        send_tls(c);
        c->ready = c->secure > 0;
        flush(c);
    }

    /* Once the handshake is done, the parser gets what has been decrypted. */
    int got = 0;
    while (c->secure > 0 && !c->closing && (got = at_tls_read(c->tls, text, sizeof text)) > 0) {
        parse(c, (const char *)text, (size_t)got);
    }
    if (got < 0) {
        fail(c, got == AT_TLS_END ? "the other side closed the connection" : at_tls_error(c->tls));
        return;
    }

    /* The certificate is not one of this cluster's masters, or not the name's. */
    if (c->secure < 0) {
        fail(c, at_tls_error(c->tls));
    }
}

/**
 * Provides room for what the master sends.
 * @param h     the connection
 * @param size  how much libuv would like
 * @param buf   set to the room
 */
static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    at_httpc *c = h->data;
    (void)size;
    *buf = uv_buf_init(c->in, sizeof c->in);
}

/**
 * Called when the master has sent something, or closed the connection.
 * @param s    the connection
 * @param n    how many bytes, or an error
 * @param buf  the bytes
 */
static void on_bytes(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    at_httpc *c = s->data;
    if (n < 0) {
        fail(c, "the other side closed the connection");
        return;
    }
    if (n == 0 || c->closing) {
        return;
    }

    if (c->tls) {
        decrypt(c, buf->base, (size_t)n);
        return;
    }
    parse(c, buf->base, (size_t)n);
}

/* ---- opening ---- */

/* What the parser of answers calls. */
static const llhttp_settings_t settings = {
    .on_message_begin         = on_begin,
    .on_header_field          = on_field,
    .on_header_value          = on_value,
    .on_header_value_complete = on_value_end,
    .on_headers_complete      = on_head_end,
    .on_body                  = on_body,
    .on_message_complete      = on_end,
};

/**
 * Called when the connection is made, or cannot be: starts TLS, if it is used.
 * @param req     the request
 * @param status  0, or an error
 */
static void on_connected(uv_connect_t *req, int status) {
    at_httpc *c = req->data;
    if (c->closing) {
        return;
    }
    if (status < 0 || uv_read_start((uv_stream_t *)&c->tcp, on_room, on_bytes) != 0) {
        fail(c, "cannot connect");
        return;
    }

    if (!c->certs) {
        c->ready = 1;
        flush(c);
        return;
    }

    c->tls = at_tls_open_to(c->certs, c->name);
    if (!c->tls) {
        fail(c, "cannot start TLS");
        return;
    }
    c->secure = at_tls_handshake(c->tls);
    send_tls(c);
}

/**
 * Connects to a master's API. Requests may be sent at once: they go once the
 * connection is ready.
 * @param loop  the loop
 * @param addr  where, such as "10.0.0.5:7401"
 * @param tls   the manager's certificates, or NULL for plain HTTP
 * @param h     what to call
 * @param ctx   passed to them
 * @return      the connection, or NULL if the address is not valid
 */
at_httpc *at_httpc_open(uv_loop_t *loop, const char *addr, at_tls *tls, const at_httpc_handlers *h, void *ctx) {
    return at_httpc_open_to(loop, addr, AT_MASTER_NAME, tls, h, ctx);
}

/**
 * Connects to a server that has a name. Requests may be sent at once: they go
 * once the connection is ready.
 * @param loop  the loop
 * @param addr  where, such as "10.0.0.5:443"
 * @param name  its name, which its certificate must have, such as
 *              "ecr.eu-west-1.amazonaws.com"
 * @param tls   certificates that it must be checked against, or NULL for
 *              plain HTTP
 * @param h     what to call
 * @param ctx   passed to them
 * @return      the connection, or NULL if the address is not valid
 */
at_httpc *at_httpc_open_to(uv_loop_t *loop, const char *addr, const char *name, at_tls *tls, const at_httpc_handlers *h, void *ctx) {
    struct sockaddr_storage sa;
    if (at_addr_parse(addr, &sa) != AT_OK || strlen(name) >= sizeof((at_httpc *)NULL)->name) {
        return NULL;
    }

    at_httpc *c = at_xcalloc(1, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);

    c->h            = *h;
    c->ctx          = ctx;
    c->certs        = tls;
    c->tcp.data     = c;
    c->connect.data = c;
    llhttp_init(&c->parser, HTTP_RESPONSE, &settings);
    c->parser.data = c;

    uv_tcp_init(loop, &c->tcp);
    if (uv_tcp_connect(&c->connect, &c->tcp, (const struct sockaddr *)&sa, on_connected) != 0) {
        c->closing = 1;
        uv_close((uv_handle_t *)&c->tcp, on_closed);
        return NULL;
    }
    return c;
}

/**
 * Reads where a redirect leads: the address between the scheme and the path.
 * @param location  what the Location header says
 * @param out       set to the address
 * @param size      room in out
 * @return          nonzero if there is one, and it fits
 */
int at_httpc_where(const char *location, char *out, size_t size) {
    const char *at  = strstr(location, "://");
    size_t      len = at ? strcspn(at + 3, "/") : 0;
    if (!len || len >= size) {
        return 0;
    }
    memcpy(out, at + 3, len);
    out[len] = '\0';
    return 1;
}
