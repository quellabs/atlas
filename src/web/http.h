/* A small web server, on the event loop of the rest: for the supervisor's page
 * and for the masters' manager API. One request at a time on a connection; an
 * answer may be a stream that lasts as long as the connection. */
#ifndef ATLAS_WEB_HTTP_H
#define ATLAS_WEB_HTTP_H

#include "atlas/tls.h"

#include <stddef.h>
#include <stdint.h>

struct uv_loop_s;

/* What answers to a browser say besides Cache-Control: they may not be framed
 * by another site, or load anything from one. */
#define AT_HTTP_BROWSER                                                                            \
    "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n" \
    "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src data:; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n"

/* Room for the header Atlas-Admin: an admin's certificate, in hex, that
 * another master passes on (docs/web.md). */
#define AT_HTTP_ADMIN_MAX 4097

typedef struct at_http at_http;

/* Valid until it is answered, or on_gone. */
typedef struct {
    struct at_http_conn *conn;
    const char          *method;
    char                 url[1024];
    char                 host[256], origin[256], cookie[2048];
    char                 mark[8];                  /* the header X-Atlas, which other sites cannot send */
    char                 stream[48];               /* the header Atlas-Stream-Id */
    char                 admin[AT_HTTP_ADMIN_MAX]; /* the header Atlas-Admin */
    char                 from[64];                 /* the address of who sent it */
    char                *body;                     /* NUL-terminated; or NULL */
    size_t               len;
    /* What the client's certificate says, with mutual TLS; or empty. */
    char           role[AT_TLS_NAME_MAX + 1], id[AT_TLS_NAME_MAX + 1];
    uint64_t       made; /* when the certificate was made, in seconds since 1970 */
    const uint8_t *cert; /* the certificate itself, as it was received */
    size_t         cert_len;
    int            loopback; /* it comes from this machine */
} at_http_request;

typedef struct {
    void (*on_request)(at_http_request *r); /* answer it, now or later */
    void (*on_gone)(at_http_request *r);    /* nobody waits for the answer any more */
    /* For browsers: a connection without TLS is sent to https, and answers
     * forbid what a page from elsewhere could do with them. */
    int page;
} at_http_handlers;

at_http *at_http_start(struct uv_loop_s *loop, const char *addr, at_tls *tls, const at_http_handlers *h);
void     at_http_stop(at_http *s);

void at_http_answer(at_http_request *r, int status, const char *type, const char *headers, const void *body, size_t len);
int  at_http_can_stream(const at_http_request *r);
void at_http_stream(at_http_request *r, const char *type);
int  at_http_send(at_http_request *r, const void *data, size_t len);
void at_http_end(at_http_request *r);
int  at_http_from_page(const at_http_request *r, int secure);

#endif
