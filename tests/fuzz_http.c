/* Input: the first byte picks a chunk size, the second how the server is used,
 * the rest is what a client sends. The web server runs as it is, but without a
 * network: CMakeLists.txt gives it the functions below in place of libuv's.
 * A request that arrives at once must be the same when it arrives in chunks,
 * every request must be answered or given up once, and nothing may be left. */
#include "net/tls.h"
#include "web/http.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define CHECK(ok)    \
    do {             \
        if (!(ok)) { \
            abort(); \
        }            \
    } while (0)

/* The bits of the second byte. */
#define PAGE   1  /* for browsers */
#define TLS    2  /* the server wants TLS, which this client does not use */
#define LATER  4  /* answer after the next chunk, if the client is still there */
#define STREAM 8  /* answer with a stream, if that can be */
#define SILENT 16 /* the client stays connected, but sends no more */
#define STOP   32 /* the server stops while the client is connected */

/* ---- what is there instead of a network ---- */

static uv_connection_cb on_connection;
static uv_stream_t     *listener, *client;
static uv_alloc_cb      on_room;
static uv_read_cb       on_read;
static uv_timer_cb      on_timer; /* of the one timer, while it runs */
static uv_timer_t      *timer;
static uv_write_t      *writes[8]; /* not yet reported as sent */
static uv_write_cb      on_written[8];
static size_t           nwrites;
static uv_handle_t     *closing[8];
static uv_close_cb      on_closed[8];
static size_t           nclosing, nopen; /* handles */
static char             first[16];       /* how what the server sends begins */
static size_t           nfirst;

/* Their parameters are as libuv has them. */
/* cppcheck-suppress-begin constParameterPointer */
int uv_tcp_init(uv_loop_t *loop, uv_tcp_t *h) {
    (void)loop;
    (void)h;
    nopen++;
    return 0;
}

int uv_tcp_bind(uv_tcp_t *h, const struct sockaddr *addr, unsigned flags) {
    (void)h;
    (void)addr;
    (void)flags;
    return 0;
}

int uv_listen(uv_stream_t *s, int backlog, uv_connection_cb cb) {
    (void)backlog;
    listener      = s;
    on_connection = cb;
    return 0;
}

int uv_accept(uv_stream_t *s, uv_stream_t *c) {
    CHECK(s == listener);
    client = c;
    return 0;
}

int uv_tcp_getpeername(const uv_tcp_t *h, struct sockaddr *name, int *len) {
    (void)h;
    CHECK((size_t)*len >= sizeof(struct sockaddr_in));
    *len = sizeof(struct sockaddr_in);
    return uv_ip4_addr("127.0.0.1", 5000, (struct sockaddr_in *)name);
}

int uv_read_start(uv_stream_t *s, uv_alloc_cb room, uv_read_cb cb) {
    CHECK(s == client);
    on_room = room;
    on_read = cb;
    return 0;
}

int uv_write(uv_write_t *req, uv_stream_t *s, const uv_buf_t bufs[], unsigned n, uv_write_cb cb) {
    CHECK(s == client && n == 1 && nwrites < sizeof writes / sizeof *writes);
    for (size_t i = 0; i < bufs[0].len && nfirst < sizeof first; i++) {
        first[nfirst++] = bufs[0].base[i];
    }
    req->handle         = s;
    writes[nwrites]     = req;
    on_written[nwrites] = cb;
    nwrites++;
    return 0;
}

int uv_timer_init(uv_loop_t *loop, uv_timer_t *t) {
    (void)loop;
    timer = t;
    nopen++;
    return 0;
}

int uv_timer_start(uv_timer_t *t, uv_timer_cb cb, uint64_t timeout, uint64_t repeat) {
    (void)timeout;
    (void)repeat;
    CHECK(t == timer);
    on_timer = cb;
    return 0;
}

int uv_timer_stop(uv_timer_t *t) {
    CHECK(t == timer);
    on_timer = NULL;
    return 0;
}

void uv_close(uv_handle_t *h, uv_close_cb cb) {
    CHECK(nclosing < sizeof closing / sizeof *closing);
    for (size_t i = 0; i < nclosing; i++) {
        CHECK(closing[i] != h);
    }
    if (h == (uv_handle_t *)timer) {
        on_timer = NULL;
    }
    if (h == (uv_handle_t *)client) {
        on_read = NULL;
    }
    closing[nclosing]   = h;
    on_closed[nclosing] = cb;
    nclosing++;
}

/* The certificate is never used: a client that begins as TLS does is refused. */
at_tls_session *at_tls_open(at_tls *t, int server) {
    CHECK(t && server);
    return NULL;
}

void at_tls_free(at_tls *t) {
    (void)t;
}

/* cppcheck-suppress-end constParameterPointer */

/* What the event loop does between two reads: writes end before the handle that
 * they are of has closed, and fail if it is closing. */
static void turn(void) {
    int status = client && !on_read ? UV_ECANCELED : 0;
    while (nwrites) {
        uv_write_t *req = writes[0];
        uv_write_cb cb  = on_written[0];
        nwrites--;
        memmove(writes, writes + 1, nwrites * sizeof *writes);
        memmove(on_written, on_written + 1, nwrites * sizeof *on_written);
        cb(req, status);
    }

    while (nclosing) {
        nclosing--;
        nopen--;
        on_closed[nclosing](closing[nclosing]);
    }
}

/* ---- the requests ---- */

static int              how;
static at_http_request *held;     /* not answered yet */
static size_t           requests; /* how many there were */
static int              gone;     /* the client left before the answer */
static uint64_t         hash;     /* of the first */

static void add(const char *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        hash = hash * 31 + (unsigned char)data[i];
    }
    hash = hash * 31 + n;
}

/* A header that is kept ends in its own room, and is one line: it may be put in
 * a header that Atlas sends. */
static void check_text(const char *text, size_t size) {
    size_t n = strnlen(text, size);
    CHECK(n < size && !memchr(text, '\r', n) && !memchr(text, '\n', n));
    if (requests == 1) {
        add(text, n);
    }
}

static void answer(at_http_request *r) {
    held = NULL;
    if (!(how & STREAM) || !at_http_can_stream(r)) {
        at_http_answer(r, 200, "text/plain", "", "ok", 2);
        return;
    }
    at_http_stream(r, "text/plain");
    CHECK(at_http_send(r, "ok", 2) == 0);
    at_http_end(r);
}

static void on_request(at_http_request *r) {
    CHECK(!held && !(how & TLS)); /* one at a time; without TLS it gets no further */
    requests++;
    check_text(r->method, 32);
    check_text(r->url, sizeof r->url);
    check_text(r->host, sizeof r->host);
    check_text(r->origin, sizeof r->origin);
    check_text(r->cookie, sizeof r->cookie);
    check_text(r->mark, sizeof r->mark);
    check_text(r->stream, sizeof r->stream);
    check_text(r->account, sizeof r->account);

    /* Without TLS there is no certificate that says who it is. */
    CHECK(!r->role[0] && !r->id[0] && r->loopback && !strcmp(r->from, "127.0.0.1"));
    CHECK(r->body ? !r->body[r->len] : !r->len);
    if (requests == 1 && r->body) {
        add(r->body, r->len);
    }
    at_http_from_page(r, 1);

    held = r;
    if (!(how & LATER)) {
        answer(r);
    }
}

static void on_gone(at_http_request *r) {
    CHECK(r == held);
    held = NULL;
    gone = 1;
}

/* ---- a connection ---- */

static void receive(const uint8_t *data, size_t n) {
    uv_buf_t b;
    on_room((uv_handle_t *)client, 65536, &b);
    n = n < b.len ? n : b.len;
    memcpy(b.base, data, n);
    on_read(client, (ssize_t)n, &b);
}

/* Ends the connection in one of the ways in which it can end. */
static void finish(at_http *s) {
    uv_buf_t none = { 0 };
    if ((how & SILENT) && on_timer) {
        on_timer(timer);
    } else if (!(how & STOP) && on_read) {
        on_read(client, UV_EOF, &none);
    }
    at_http_stop(s);
    turn();
    CHECK(!held && !nopen && !nwrites);
}

static void run(const uint8_t *data, size_t size, size_t chunk) {
    static char      certificate;
    at_http_handlers h = { on_request, on_gone, (how & PAGE) != 0 };
    requests           = 0;
    hash               = 0;
    nfirst             = 0;
    gone               = 0;
    at_http *s         = at_http_start(NULL, "127.0.0.1:7401", how & TLS ? (at_tls *)&certificate : NULL, &h);
    CHECK(s);
    on_connection(listener, 0);

    for (size_t i = 0; i < size && on_read; i += chunk) {
        int waiting = held != NULL;
        receive(data + i, size - i < chunk ? size - i : chunk);
        if (waiting && held) {
            answer(held);
        }
        turn();
    }
    finish(s);

    /* Whatever it sends is an answer. */
    CHECK(!nfirst || (nfirst == sizeof first && !memcmp(first, "HTTP/1.1 ", 9)));
    CHECK(!requests || nfirst || gone);
    client = NULL;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) {
        return 0;
    }
    how = data[1];
    run(data + 2, size - 2, 16384); /* as much as the server reads at once */
    size_t   whole = requests;
    uint64_t same  = hash;

    /* In chunks there may be more: what follows a request too soon ends the
     * connection, and in one piece that is before the request is handled. */
    run(data + 2, size - 2, (size_t)data[0] + 1);
    CHECK(!whole || (requests && hash == same));
    return 0;
}
