/* An HTTP/1.1 client connection, over TLS or not: how a manager talks with a
 * master's API. With TLS, the master's certificate must be of the cluster's
 * CA and have the name AT_MASTER_NAME (docs/setup.md). The masters also ask
 * Amazon for passwords with it, with the public CAs (at_tls_load_public), and
 * Amazon's name.
 *
 * One request at a time; the connection stays open for the next. What comes
 * back is handed on as it arrives, so that an answer can be a stream. */
#ifndef ATLAS_HTTPC_H
#define ATLAS_HTTPC_H

#include "atlas/tls.h"

#include <stddef.h>
#include <uv.h>

typedef struct at_httpc at_httpc;

/* Called while the connection is open; any of them may close it. After
 * on_gone it has closed itself, and must be forgotten. */
typedef struct {
    void (*on_head)(at_httpc *c, int status, const char *location, void *ctx);
    void (*on_body)(at_httpc *c, const char *data, size_t n, void *ctx);
    void (*on_end)(at_httpc *c, void *ctx);
    void (*on_gone)(at_httpc *c, const char *why, void *ctx);
} at_httpc_handlers;

at_httpc *at_httpc_open(uv_loop_t *loop, const char *addr, at_tls *tls, const at_httpc_handlers *h, void *ctx);
at_httpc *at_httpc_open_to(uv_loop_t *loop, const char *addr, const char *name, at_tls *tls, const at_httpc_handlers *h, void *ctx);
void      at_httpc_send(at_httpc *c, const char *method, const char *path, const char *headers, const void *body, size_t len);
void      at_httpc_send_as(at_httpc *c, const char *method, const char *path, const char *type, const char *headers, const void *body, size_t len);
void      at_httpc_close(at_httpc *c);
int       at_httpc_where(const char *location, char *out, size_t size);

#endif
