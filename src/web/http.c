#include "web/http.h"

#include "atlas/net.h"
#include "core/util.h"
#include "net/tls.h"

#include <llhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <uv.h>

#define PAGE_CONNS 64          /* a page has few visitors */
#define API_CONNS  1024        /* each manager keeps a stream, and makes calls next to it */
#define QUEUE_MAX  (16u << 20) /* bytes of a stream that a client has not taken yet */
#define HEAD_MAX   16384u
#define BODY_MAX   (2u * AT_MAX_DOCUMENT + 4096u) /* a document as a JSON string, with room for escapes */
#define BUFFER     16384
#define SILENCE_MS 30000 /* how long a browser may keep us waiting */
#define TLS_FIRST  0x16  /* the first byte of every TLS connection (RFC 8446, 5.1) */

/* What every answer to a browser says: nothing of this may be kept, framed by
 * another site, or load anything from one. */
#define SAFETY "Cache-Control: no-store\r\n" AT_HTTP_BROWSER

typedef struct at_http_conn {
    uv_tcp_t             tcp;
    uv_timer_t           timer;
    at_http             *server;
    struct at_http_conn *prev, *next;
    int                  handles, closing;
    at_tls_session      *tls;
    int                  secure; /* the handshake is done */
    int                  plain;  /* it does not use TLS, though it should */

    llhttp_t        parser;
    at_http_request r;
    char            name[16];  /* of the header that is being read */
    size_t          head;      /* how many bytes of headers there were */
    int             complete;  /* a request has arrived */
    int             asked;     /* it is being handled */
    int             writing;   /* the answer is on its way */
    int             streaming; /* the answer is a stream, which has begun */
    int             keep;      /* stay connected */
    int             old;       /* the request is in a version of HTTP before 1.1, which has no chunks */
    char            in[BUFFER];
} conn;

struct at_http {
    uv_tcp_t          tcp;
    llhttp_settings_t settings;
    at_tls           *tls;
    at_http_handlers  h;
    conn             *conns;
    size_t            nconns;
    int               closing, closed; /* the socket */
};

/* Bytes being sent. */
typedef struct {
    uv_write_t req;
    uint8_t   *data;
    int        answer; /* they are the end of an answer */
} sending;

/* ---- closing ---- */

/**
 * Frees a server once nothing uses it.
 * @param s  the server
 */
static void maybe_free(at_http *s) {
    if (!s->closed || s->conns) {
        return;
    }
    at_tls_free(s->tls);
    free(s);
}

/**
 * Called when one of a connection's handles has closed.
 * @param h  the handle
 */
static void on_part_closed(uv_handle_t *h) {
    conn    *c = h->data;
    at_http *s = c->server;
    if (--c->handles) {
        return;
    }

    *(c->prev ? &c->prev->next : &s->conns) = c->next;
    if (c->next) {
        c->next->prev = c->prev;
    }
    s->nconns--;

    at_tls_close(c->tls);
    free(c->r.body);
    free(c);
    maybe_free(s);
}

/**
 * Closes a connection.
 * @param c  the connection
 */
static void hang_up(conn *c) {
    if (c->closing) {
        return;
    }
    c->closing = 1;
    if (c->asked) {
        c->asked = 0;
        c->server->h.on_gone(&c->r);
    }
    uv_close((uv_handle_t *)&c->tcp, on_part_closed);
    uv_close((uv_handle_t *)&c->timer, on_part_closed);
}

/**
 * Closes a connection on which nothing happens.
 * @param timer  its timer
 */
static void on_silence(uv_timer_t *timer) {
    hang_up(timer->data);
}

/* ---- sending ---- */

/**
 * Called when bytes have been sent.
 * @param req     the write
 * @param status  negative if it failed
 */
static void on_sent(uv_write_t *req, int status) {
    sending *w = req->data;
    conn    *c = req->handle->data;
    if (w->answer) {
        c->writing = 0;
    }
    if (status < 0 || (w->answer && !c->keep)) {
        hang_up(c);
    }
    free(w->data);
    free(w);
}

/**
 * Sends bytes as they are.
 * @param c       the connection
 * @param data    the bytes, which are freed
 * @param n       how many
 * @param answer  whether they are the end of an answer
 */
static void send_raw(conn *c, uint8_t *data, size_t n, int answer) {
    sending *w  = at_xcalloc(1, sizeof *w);
    uv_buf_t b  = uv_buf_init((char *)data, (unsigned)n);
    w->data     = data;
    w->answer   = answer;
    w->req.data = w;

    if (c->closing || uv_write(&w->req, (uv_stream_t *)&c->tcp, &b, 1, on_sent) != 0) {
        free(data);
        free(w);
        hang_up(c);
    }
}

/**
 * Sends what TLS has to send.
 * @param c       the connection
 * @param answer  whether it is the end of an answer
 */
static void send_tls(conn *c, int answer) {
    size_t   n;
    uint8_t *data = at_tls_take(c->tls, &n);
    if (data) {
        send_raw(c, data, n, answer);
    }
}

/**
 * Names an HTTP status.
 * @param status  the status
 * @return        its name
 */
static const char *status_name(int status) {
    switch (status) {
    case 200:
        return "OK";
    case 202:
        return "Accepted";

    case 302:
        return "Found";
    case 307:
        return "Temporary Redirect";

    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";

    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";

    case 409:
        return "Conflict";
    case 410:
        return "Gone";
    case 429:
        return "Too Many Requests";

    case 500:
        return "Internal Server Error";
    case 502:
        return "Bad Gateway";

    case 504:
        return "Gateway Timeout";
    case 505:
        return "HTTP Version Not Supported";

    default:
        return "Service Unavailable";
    }
}

/**
 * Sends bytes, encrypted if the connection uses TLS.
 * @param c       the connection
 * @param data    the bytes, which are freed
 * @param n       how many
 * @param answer  whether they are the end of an answer
 */
static void send_bytes(conn *c, uint8_t *data, size_t n, int answer) {
    if (!c->tls) {
        send_raw(c, data, n, answer);
        return;
    }
    if (at_tls_write(c->tls, data, n) == 0) {
        send_tls(c, answer);
    } else {
        hang_up(c);
    }
    free(data);
}

/**
 * Tells which headers go with every answer.
 * @param c  the connection
 * @return   the headers, each ending with "\r\n"
 */
static const char *usual_headers(const conn *c) {
    return c->server->h.page ? SAFETY : "Cache-Control: no-store\r\n";
}

/**
 * Answers a request.
 * @param r        the request, which is not valid any more after this
 * @param status   the HTTP status
 * @param type     what the body is, as in Content-Type
 * @param headers  more headers, each ending with "\r\n"; or ""
 * @param body     the body
 * @param len      its length
 */
void at_http_answer(at_http_request *r, int status, const char *type, const char *headers, const void *body, size_t len) {
    /* The head, followed by the body. */
    conn    *c    = r->conn;
    size_t   size = 2048 + strlen(headers) + strlen(type) + len;
    uint8_t *all  = at_xcalloc(1, size);
    int      n    = snprintf((char *)all, size, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: %s\r\n%s%s\r\n", status, status_name(status), type, len, c->keep ? "keep-alive" : "close", usual_headers(c), headers);
    if (len) {
        memcpy(all + n, body, len);
    }

    c->asked   = 0;
    c->writing = 1;
    uv_timer_start(&c->timer, on_silence, SILENCE_MS, 0);
    send_bytes(c, all, len + (size_t)n, 1);
}

/**
 * Answers a request with a stream: a body that goes on, piece by piece, until
 * at_http_end. The request stays valid until then, or until on_gone.
 * @param r     the request
 * @param type  what the body is, as in Content-Type
 */
void at_http_stream(at_http_request *r, const char *type) {
    conn  *c    = r->conn;
    size_t size = 1024 + strlen(type);
    char  *head = at_xcalloc(1, size);
    int    n    = snprintf(head, size, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n%s\r\n", type, usual_headers(c));

    /* A stream is quiet as long as the other end likes; it ends the connection. */
    c->streaming = 1;
    c->writing   = 1;
    c->keep      = 0;
    uv_timer_stop(&c->timer);
    send_bytes(c, (uint8_t *)head, (size_t)n, 0);
}

/**
 * Tells whether a request may be answered with a stream: only one in HTTP/1.1
 * or later can, as a stream is sent in chunks.
 * @param r  the request
 * @return   nonzero if it may
 */
int at_http_can_stream(const at_http_request *r) {
    return !r->conn->old;
}

/**
 * Adds to a stream. A client that does not take what it is sent is cut off,
 * rather than let it grow without end.
 * @param r     the request, answered with at_http_stream
 * @param data  the bytes
 * @param len   how many; not 0
 * @return      0, or -1 if the stream has ended
 */
int at_http_send(at_http_request *r, const void *data, size_t len) {
    conn *c = r->conn;
    if (!c->streaming || c->closing) {
        return -1;
    }
    if (uv_stream_get_write_queue_size((uv_stream_t *)&c->tcp) > QUEUE_MAX) {
        hang_up(c);
        return -1;
    }

    /* A chunk: its length in hexadecimal, then the bytes (RFC 9112, 7.1). */
    uint8_t *chunk = at_xcalloc(1, len + 32);
    int      n     = snprintf((char *)chunk, 32, "%zx\r\n", len);
    memcpy(chunk + n, data, len);
    memcpy(chunk + n + len, "\r\n", 2);
    send_bytes(c, chunk, (size_t)n + len + 2, 0);
    return 0;
}

/**
 * Ends a stream; the connection closes once it has been sent.
 * @param r  the request, which is not valid any more after this
 */
void at_http_end(at_http_request *r) {
    conn *c = r->conn;
    if (!c->streaming) {
        return;
    }

    /* The last chunk, which is empty. */
    uint8_t *last = at_xcalloc(1, 8);
    memcpy(last, "0\r\n\r\n", 5);
    c->streaming = 0;
    c->asked     = 0;
    send_bytes(c, last, 5, 1);
}

/**
 * Checks that a request comes from a page of this server itself: it has the
 * header X-Atlas, which a page of another site cannot add without asking
 * first, and is not allowed to; and its Origin, if any, is this server.
 * @param r       the request
 * @param secure  whether the server uses TLS
 * @return        nonzero if it does
 */
int at_http_from_page(const at_http_request *r, int secure) {
    char ours[300];
    snprintf(ours, sizeof ours, "%s://%s", secure ? "https" : "http", r->host);
    return strcmp(r->mark, "1") == 0 && (!r->origin[0] || strcmp(r->origin, ours) == 0);
}

/* ---- reading a request ---- */

/**
 * Adds to a part of a request.
 * @param c     the connection
 * @param out   the part
 * @param size  room in it
 * @param at    the bytes to add
 * @param n     how many
 * @return      0, or -1 if it is too long
 */
static int add_text(conn *c, char *out, size_t size, const char *at, size_t n) {
    size_t len = strlen(out);
    c->head += n;
    if (c->head > HEAD_MAX || len + n >= size || memchr(at, '\0', n)) {
        return -1;
    }
    memcpy(out + len, at, n);
    out[len + n] = '\0';
    return 0;
}

/**
 * Called when a request begins.
 * @param p  the parser
 * @return   0, or -1 if the last one has not been answered yet
 */
static int on_begin(llhttp_t *p) {
    conn *c = p->data;
    if (c->complete || c->asked || c->writing) {
        return -1;
    }

    /* Nothing of the last request is left. */
    free(c->r.body);
    memset(&c->r, 0, sizeof c->r);
    c->r.conn  = c;
    c->head    = 0;
    c->name[0] = '\0';
    return 0;
}

/**
 * Called with a piece of the address.
 * @param p   the parser
 * @param at  the piece
 * @param n   its length
 * @return    0, or -1 if it is too long
 */
static int on_url(llhttp_t *p, const char *at, size_t n) {
    conn *c = p->data;
    return add_text(c, c->r.url, sizeof c->r.url, at, n);
}

/**
 * Called with a piece of a header's name.
 * @param p   the parser
 * @param at  the piece
 * @param n   its length
 * @return    0, or -1 if there are too many headers
 */
static int on_field(llhttp_t *p, const char *at, size_t n) {
    conn  *c   = p->data;
    size_t len = strlen(c->name);
    c->head += n;
    for (size_t i = 0; i < n && len + 1 < sizeof c->name; i++) { /* those that we know are short */
        c->name[len++] = at[i];
        c->name[len]   = '\0';
    }
    return c->head > HEAD_MAX ? -1 : 0;
}

/**
 * Called with a piece of a header's value.
 * @param p   the parser
 * @param at  the piece
 * @param n   its length
 * @return    0, or -1 if it is too long
 */
static int on_value(llhttp_t *p, const char *at, size_t n) {
    conn            *c = p->data;
    at_http_request *r = &c->r;
    if (strcasecmp(c->name, "host") == 0) {
        return add_text(c, r->host, sizeof r->host, at, n);
    }
    if (strcasecmp(c->name, "origin") == 0) {
        return add_text(c, r->origin, sizeof r->origin, at, n);
    }

    if (strcasecmp(c->name, "cookie") == 0) {
        return add_text(c, r->cookie, sizeof r->cookie, at, n);
    }
    if (strcasecmp(c->name, "x-atlas") == 0) {
        return add_text(c, r->mark, sizeof r->mark, at, n);
    }
    if (strcasecmp(c->name, "atlas-stream-id") == 0) {
        return add_text(c, r->stream, sizeof r->stream, at, n);
    }
    if (strcasecmp(c->name, "atlas-account") == 0) {
        return add_text(c, r->account, sizeof r->account, at, n);
    }

    /* Other headers are not kept, but they count. */
    c->head += n;
    return c->head > HEAD_MAX ? -1 : 0;
}

/**
 * Called at the end of a header.
 * @param p  the parser
 * @return   0
 */
static int on_value_end(llhttp_t *p) {
    conn *c    = p->data;
    c->name[0] = '\0';
    return 0;
}

/**
 * Called with a piece of the body.
 * @param p   the parser
 * @param at  the piece
 * @param n   its length
 * @return    0, or -1 if it is too long
 */
static int on_body_part(llhttp_t *p, const char *at, size_t n) {
    conn            *c = p->data;
    at_http_request *r = &c->r;
    if (r->len + n > BODY_MAX) {
        return -1;
    }

    /* It always ends with a '\0', so that it can be read as text. */
    r->body = at_xrealloc(r->body, r->len + n + 1);
    memcpy(r->body + r->len, at, n);
    r->len += n;
    r->body[r->len] = '\0';
    return 0;
}

/**
 * Called when a whole request has arrived.
 * @param p  the parser
 * @return   0
 */
static int on_end(llhttp_t *p) {
    conn *c     = p->data;
    c->complete = 1;
    c->keep     = llhttp_should_keep_alive(p);
    c->r.method = llhttp_method_name(llhttp_get_method(p));

    /* A stream is sent in chunks, which only HTTP/1.1 has (RFC 9112, 6.1). */
    int major = llhttp_get_http_major(p), minor = llhttp_get_http_minor(p);
    c->old = major < 1 || (major == 1 && minor < 1);
    return 0;
}

/**
 * Sends a browser that does not use TLS to the address where it does.
 * @param c  the connection
 */
static void use_tls(conn *c) {
    static const char text[] = "Use https://";
    static const char good[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.:-[]";
    char              where[300];
    int               ok = strspn(c->r.host, good) == strlen(c->r.host);
    snprintf(where, sizeof where, "Location: https://%s/\r\n", ok ? c->r.host : "");
    c->keep = 0;
    at_http_answer(&c->r, 302, "text/plain", where, text, sizeof text - 1);
}

/**
 * Puts in the request who sent it: the address, and what the client's
 * certificate says. A browser has none.
 * @param c  the connection
 */
static void tell_who(conn *c) {
    struct sockaddr_storage sa;
    int                     len = sizeof sa;
    if (uv_tcp_getpeername(&c->tcp, (struct sockaddr *)&sa, &len) == 0) {
        uv_ip_name((const struct sockaddr *)&sa, c->r.from, sizeof c->r.from);
        c->r.loopback = at_addr_loopback(&sa);
    }

    const char *role = c->tls ? at_tls_peer_role(c->tls) : NULL;
    const char *id   = c->tls ? at_tls_peer_id(c->tls) : NULL;
    if (!role || !id) {
        return;
    }
    snprintf(c->r.role, sizeof c->r.role, "%s", role);
    snprintf(c->r.id, sizeof c->r.id, "%s", id);
    c->r.made = at_tls_peer_made(c->tls);
}

/**
 * Handles bytes of requests.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void parse(conn *c, const char *data, size_t n) {
    if (llhttp_execute(&c->parser, data, n) != HPE_OK) {
        hang_up(c);
        return;
    }
    if (!c->complete) {
        return;
    }
    c->complete = 0;
    c->asked    = 1;
    uv_timer_stop(&c->timer);

    tell_who(c);
    if (c->plain) {
        use_tls(c);
        return;
    }
    c->server->h.on_request(&c->r);
}

/* ---- connections ---- */

/**
 * Handles encrypted bytes.
 * @param c     the connection
 * @param data  the bytes
 * @param n     how many
 */
static void decrypt(conn *c, const char *data, size_t n) {
    at_tls_feed(c->tls, (const uint8_t *)data, n);
    if (!c->secure) {
        c->secure = at_tls_handshake(c->tls);
        send_tls(c, 0);
    }

    /* Once the handshake is done, the parser gets what has been decrypted. */
    while (c->secure > 0 && !c->closing) {
        uint8_t text[BUFFER];
        int     got = at_tls_read(c->tls, text, sizeof text);
        if (got == 0) {
            break;
        }
        if (got < 0) {
            hang_up(c);
        } else {
            parse(c, (const char *)text, (size_t)got);
        }
    }

    /* The handshake failed. */
    if (c->secure < 0) {
        hang_up(c);
    }
}

/**
 * Provides room for what a browser sends.
 * @param h     its connection
 * @param size  how much libuv would like
 * @param buf   set to the room
 */
static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    conn *c = h->data;
    (void)size;
    *buf = uv_buf_init(c->in, sizeof c->in);
}

/**
 * Called when a browser has sent something.
 * @param s    its connection
 * @param n    how many bytes, or an error
 * @param buf  the bytes
 */
static void on_bytes(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    conn *c = s->data;
    if (n < 0) {
        hang_up(c);
    }
    if (n <= 0 || c->closing) {
        return;
    }

    /* Someone who types the address of the page without https gets there
     * too; anything else must use TLS if the server does. */
    if (c->server->tls && !c->tls && !c->plain) {
        c->plain = (unsigned char)buf->base[0] != TLS_FIRST;
        c->tls   = c->plain ? NULL : at_tls_open(c->server->tls, 1);
        if ((c->plain && !c->server->h.page) || (!c->plain && !c->tls)) {
            hang_up(c);
            return;
        }
    }

    if (c->tls) {
        decrypt(c, buf->base, (size_t)n);
    } else {
        parse(c, buf->base, (size_t)n);
    }
}

/**
 * Tells how many connections a server takes at once.
 * @param s  the server
 * @return   the number
 */
static size_t max_conns(const at_http *s) {
    return s->h.page ? PAGE_CONNS : API_CONNS;
}

/**
 * Called when a client connects.
 * @param listener  the server's socket
 * @param status    negative if it failed
 */
static void on_visitor(uv_stream_t *listener, int status) {
    at_http *s = listener->data;
    if (status < 0 || s->closing) {
        return;
    }

    /* It stays in the list until both of its handles have closed. */
    conn *c    = at_xcalloc(1, sizeof *c);
    c->server  = s;
    c->next    = s->conns;
    c->handles = 2;
    if (c->next) {
        c->next->prev = c;
    }
    s->conns = c;
    s->nconns++;

    uv_tcp_init(listener->loop, &c->tcp);
    uv_timer_init(listener->loop, &c->timer);
    llhttp_init(&c->parser, HTTP_REQUEST, &s->settings);
    c->tcp.data = c->timer.data = c->parser.data = c;
    uv_timer_start(&c->timer, on_silence, SILENCE_MS, 0);
    if (uv_accept(listener, (uv_stream_t *)&c->tcp) != 0 || s->nconns > max_conns(s) || uv_read_start((uv_stream_t *)&c->tcp, on_room, on_bytes) != 0) {
        hang_up(c);
    }
}

/* ---- the server ---- */

/**
 * Called when the server's socket has closed.
 * @param h  the socket
 */
static void on_socket_closed(uv_handle_t *h) {
    at_http *s = h->data;
    s->closed  = 1;
    maybe_free(s);
}

/**
 * Starts a web server.
 * @param loop  the event loop
 * @param addr  the address to listen on, such as "0.0.0.0:7401" or "[::]:7401"
 * @param tls   the certificate, which is taken over; or NULL for no TLS
 * @param h     what to do with requests, which is copied
 * @return      the server, or NULL if that address cannot be used
 */
at_http *at_http_start(uv_loop_t *loop, const char *addr, at_tls *tls, const at_http_handlers *h) {
    struct sockaddr_storage sa;
    at_http                *s = at_xcalloc(1, sizeof *s);
    s->tls                    = tls;
    s->h                      = *h;

    /* What llhttp calls as it reads a request. */
    llhttp_settings_init(&s->settings);
    s->settings.on_message_begin         = on_begin;
    s->settings.on_url                   = on_url;
    s->settings.on_header_field          = on_field;
    s->settings.on_header_value          = on_value;
    s->settings.on_header_value_complete = on_value_end;
    s->settings.on_body                  = on_body_part;
    s->settings.on_message_complete      = on_end;

    uv_tcp_init(loop, &s->tcp);
    s->tcp.data = s;
    if (at_addr_parse(addr, &sa) != AT_OK || uv_tcp_bind(&s->tcp, (const struct sockaddr *)&sa, 0) != 0 || uv_listen((uv_stream_t *)&s->tcp, (int)max_conns(s), on_visitor) != 0) {
        at_http_stop(s);
        return NULL;
    }
    return s;
}

/**
 * Stops a web server. It is freed once the event loop has closed its
 * connections.
 * @param s  the server, or NULL
 */
void at_http_stop(at_http *s) {
    if (!s || s->closing) {
        return;
    }
    s->closing = 1;
    for (conn *c = s->conns; c; c = c->next) {
        hang_up(c);
    }
    uv_close((uv_handle_t *)&s->tcp, on_socket_closed);
}
