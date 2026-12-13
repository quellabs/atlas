#include "worker/docker/docker.h"
#include "core/util.h"

#include <llhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define BODY_MAX (16u * 1024u * 1024u)
#define TAIL     65536u

#ifdef _WIN32
#define DEFAULT_PATH "\\\\.\\pipe\\docker_engine"
#else
#define DEFAULT_PATH "/var/run/docker.sock"
#endif

/* One connection per request: simple, and cheap on a local socket. */
typedef struct request {
    uv_pipe_t         pipe;
    uv_timer_t        timer;
    uv_connect_t      connect_req;
    uv_write_t        write_req;
    llhttp_t          parser;
    llhttp_settings_t settings;
    at_docker        *d;
    struct request   *prev, *next;
    char             *out;
    char             *body;
    size_t            len, cap;
    int               flags, status, complete, done, open_handles;
    at_docker_cb      cb;
    void             *ctx;
    char              read_buf[16384];
} request;

struct at_docker {
    uv_loop_t *loop;
    char       path[256];
    request   *requests;
    int        closing;
};

/**
 * Called when one of a request's handles has closed. After the last one,
 * reports the result and frees the request.
 * @param h  the pipe or the timer
 */
static void on_closed(uv_handle_t *h) {
    request *r = h->data;
    if (--r->open_handles) {
        return;
    }

    /* Take it out of the list. */
    if (r->prev) {
        r->prev->next = r->next;
    } else {
        r->d->requests = r->next;
    }
    if (r->next) {
        r->next->prev = r->prev;
    }

    /* After at_docker_close, no callbacks follow. */
    if (!r->d->closing) {
        r->cb(r->status, r->body ? r->body : "", r->len, r->ctx);
    }
    free(r->out);
    free(r->body);
    free(r);
}

/**
 * Ends a request. The callback follows once its handles have closed. Does
 * nothing if it has already ended.
 * @param r       the request
 * @param status  the HTTP status, or 0 if Docker could not be reached
 */
static void finish(request *r, int status) {
    if (r->done) {
        return;
    }
    r->done   = 1;
    r->status = status;
    uv_close((uv_handle_t *)&r->pipe, on_closed);
    uv_close((uv_handle_t *)&r->timer, on_closed);
}

/**
 * Collects a piece of the response body.
 * @param p   the HTTP parser, which points to its request
 * @param at  the bytes
 * @param n   how many
 * @return    0, or -1 if the body is too large
 */
static int on_body(llhttp_t *p, const char *at, size_t n) {
    /* With AT_DOCKER_TAIL only the end is kept. */
    request *r = p->data;
    if ((r->flags & AT_DOCKER_TAIL) && r->len > TAIL) {
        memmove(r->body, r->body + r->len - TAIL, TAIL);
        r->len = TAIL;
    }

    if (r->len + n > BODY_MAX) {
        return -1;
    }
    if (r->len + n + 1 > r->cap) {
        r->cap  = (r->len + n + 1) * 2;
        r->body = at_xrealloc(r->body, r->cap);
    }

    /* It always ends with a '\0', so that it can be read as text. */
    memcpy(r->body + r->len, at, n);
    r->len += n;
    r->body[r->len] = 0;
    return 0;
}

/**
 * Notes that the whole response has arrived.
 * @param p  the HTTP parser, which points to its request
 * @return   0
 */
static int on_complete(llhttp_t *p) {
    ((request *)p->data)->complete = 1;
    return 0;
}

/**
 * Gives libuv the request's buffer to read into.
 * @param h          the pipe
 * @param suggested  the size libuv suggests
 * @param buf        set to the buffer
 */
static void on_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
    (void)suggested;
    request *r = h->data;
    *buf       = uv_buf_init(r->read_buf, sizeof r->read_buf);
}

/**
 * Feeds what Docker sent to the HTTP parser.
 * @param s    the pipe
 * @param n    how many bytes, or an error if negative
 * @param buf  the bytes
 */
static void on_read(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    request *r = s->data;
    if (n == 0 || r->done) {
        return;
    }

    /* A complete response ends the request, and so does an error before one. */
    int err = n > 0 ? (int)llhttp_execute(&r->parser, buf->base, (size_t)n)
                    : (int)llhttp_finish(&r->parser); /* a body may end with the connection */
    if (r->complete) {
        finish(r, llhttp_get_status_code(&r->parser));
    } else if (err != HPE_OK || n < 0) {
        finish(r, 0);
    }
}

/**
 * Called when the request has been sent.
 * @param w       the write
 * @param status  negative if it failed
 */
static void on_written(uv_write_t *w, int status) {
    if (status < 0) {
        finish(w->data, 0);
    }
}

/**
 * Sends the request once the pipe is connected.
 * @param c       the connect request
 * @param status  negative if it failed
 */
static void on_connected(uv_connect_t *c, int status) {
    request *r = c->data;
    if (r->done) {
        return;
    }
    uv_buf_t buf      = uv_buf_init(r->out, (unsigned)strlen(r->out));
    r->write_req.data = r;
    if (status < 0 || uv_read_start((uv_stream_t *)&r->pipe, on_alloc, on_read) != 0 || uv_write(&r->write_req, (uv_stream_t *)&r->pipe, &buf, 1, on_written) != 0) {
        finish(r, 0);
    }
}

/**
 * Gives up on a request that takes too long.
 * @param t  the request's timer
 */
static void on_timeout(uv_timer_t *t) {
    finish(t->data, 0);
}

/**
 * Prepares to talk to Docker. Nothing is connected until the first request.
 * @param loop  the event loop
 * @param path  the socket or named pipe, or NULL for the platform's default
 * @return      the Docker connection
 */
at_docker *at_docker_create(uv_loop_t *loop, const char *path) {
    at_docker *d = at_xcalloc(1, sizeof *d);
    d->loop      = loop;
    snprintf(d->path, sizeof d->path, "%s", path ? path : DEFAULT_PATH);
    return d;
}

/**
 * Cancels the requests in progress. No callbacks follow.
 * @param d  the Docker connection
 */
void at_docker_close(at_docker *d) {
    d->closing = 1;
    for (request *r = d->requests; r; r = r->next) {
        finish(r, 0);
    }
}

/**
 * Frees the connection. Call it once the loop has finished.
 * @param d  the Docker connection
 */
void at_docker_free(at_docker *d) {
    free(d);
}

/**
 * Sends a request to Docker, on a connection of its own: simple, and cheap on
 * a local socket. The callback is never called directly from here.
 * @param d           the Docker connection
 * @param method      the HTTP method
 * @param path        the path, with any query
 * @param body        JSON, or NULL
 * @param login       the value of X-Registry-Auth, or NULL
 * @param timeout_ms  how long it may take
 * @param flags       AT_DOCKER_TAIL, or 0
 * @param cb          called with the result
 * @param ctx         passed to cb
 */
static void send_request(at_docker *d, const char *method, const char *path, const char *body, const char *login,
                         uint32_t timeout_ms, int flags, at_docker_cb cb, void *ctx) {
    if (d->closing) {
        return;
    }

    request *r = at_xcalloc(1, sizeof *r);
    r->d       = d;
    r->flags   = flags;
    r->cb      = cb;
    r->ctx     = ctx;

    /* It stays in the list until its handles have closed, so that
     * at_docker_close can find it. */
    r->next = d->requests;
    if (r->next) {
        r->next->prev = r;
    }
    d->requests = r;

    size_t cap = strlen(path) + (body ? strlen(body) : 0) + (login ? strlen(login) : 0) + 256;
    r->out     = at_xcalloc(1, cap);
    snprintf(r->out, cap,
             "%s %s HTTP/1.1\r\nHost: docker\r\nConnection: close\r\n"
             "Content-Type: application/json\r\n%s%s%sContent-Length: %zu\r\n\r\n%s",
             method, path, login ? "X-Registry-Auth: " : "", login ? login : "", login ? "\r\n" : "", body ? strlen(body) : 0, body ? body : "");

    llhttp_settings_init(&r->settings);
    r->settings.on_body             = on_body;
    r->settings.on_message_complete = on_complete;
    llhttp_init(&r->parser, HTTP_RESPONSE, &r->settings);
    r->parser.data = r;

    uv_pipe_init(d->loop, &r->pipe, 0);
    uv_timer_init(d->loop, &r->timer);
    r->pipe.data = r->timer.data = r->connect_req.data = r;
    r->open_handles                                    = 2;
    uv_timer_start(&r->timer, on_timeout, timeout_ms, 0);
    uv_pipe_connect(&r->connect_req, &r->pipe, d->path, on_connected);
}

/**
 * Sends a request to Docker. The callback is never called directly from here.
 * @param d           the Docker connection
 * @param method      the HTTP method
 * @param path        the path, with any query
 * @param body        JSON, or NULL
 * @param timeout_ms  how long it may take
 * @param flags       AT_DOCKER_TAIL, or 0
 * @param cb          called with the result
 * @param ctx         passed to cb
 */
void at_docker_request(at_docker *d, const char *method, const char *path, const char *body,
                       uint32_t timeout_ms, int flags, at_docker_cb cb, void *ctx) {
    send_request(d, method, path, body, NULL, timeout_ms, flags, cb, ctx);
}

/**
 * Asks Docker to pull an image.
 * @param d           the Docker connection
 * @param path        the path, with the query
 * @param login       the value of X-Registry-Auth, or NULL
 * @param timeout_ms  how long it may take
 * @param cb          called with the result, of which only the end is kept
 * @param ctx         passed to cb
 */
void at_docker_pull(at_docker *d, const char *path, const char *login, uint32_t timeout_ms, at_docker_cb cb, void *ctx) {
    send_request(d, "POST", path, NULL, login, timeout_ms, AT_DOCKER_TAIL, cb, ctx);
}

/**
 * Tells what went wrong, from Docker's answer: {"message": "..."}.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param out     set to the text
 * @param size    room in out
 */
void at_docker_error(int status, const char *body, size_t len, char *out, size_t size) {
    if (status == 0) {
        snprintf(out, size, "cannot reach Docker");
        return;
    }

    yyjson_doc *doc = yyjson_read(body, len, 0);
    const char *m   = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "message"));
    if (m) {
        snprintf(out, size, "%s", m);
    } else {
        snprintf(out, size, "Docker returned status %d", status);
    }
    yyjson_doc_free(doc);
}

/**
 * Encodes text for use in a URL.
 * @param s  the text
 * @return   the encoded text, to be freed
 */
char *at_docker_encode(const char *s) {
    char *out = at_xcalloc(strlen(s) * 3 + 1, 1), *p = out;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c)) {
            *p++ = (char)c;
            continue;
        }
        p += sprintf(p, "%%%02X", c);
    }
    return out;
}
