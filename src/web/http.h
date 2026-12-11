/* A small web server, on the event loop of the rest. It serves one page to a
 * few people, so it is kept simple: one request at a time on a connection. */
#ifndef ATLAS_WEB_HTTP_H
#define ATLAS_WEB_HTTP_H

#include "atlas/tls.h"

#include <stddef.h>

struct uv_loop_s;

typedef struct at_http at_http;

/* Valid until it is answered, or on_gone. */
typedef struct {
    struct at_http_conn *conn;
    const char          *method;
    char                 url[1024];
    char                 host[256], origin[256], cookie[2048];
    char                 mark[8];  /* the header X-Atlas, which other sites cannot send */
    char                 from[64]; /* the browser's address */
    char                *body;     /* NUL-terminated; or NULL */
    size_t               len;
} at_http_request;

typedef struct {
    void (*on_request)(at_http_request *r); /* answer it, now or later */
    void (*on_gone)(at_http_request *r);    /* nobody waits for the answer any more */
} at_http_handlers;

at_http *at_http_start(struct uv_loop_s *loop, const char *host, int port, at_tls *tls, const at_http_handlers *h);
void     at_http_stop(at_http *s);

void at_http_answer(at_http_request *r, int status, const char *type, const char *headers, const void *body, size_t len);

#endif
