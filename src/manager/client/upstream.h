/* A manager's connection to the masters, through the API (docs/managers.md):
 * what the supervisor uses, and what any manager does.
 *
 * It enters the cluster at one master's API address, and follows redirects to
 * the leader. It subscribes, and hands on the events as the messages that a
 * session would have brought; what it is asked to send becomes calls. When
 * the stream ends, or nothing is heard for a minute, it starts again at that
 * one address, with the epoch it holds, so that it resumes as the same
 * instance. It accepts a master only if that leads the instance it belongs
 * to, or one that a recovery made from it (master/client/identity.h). */
#ifndef ATLAS_UPSTREAM_H
#define ATLAS_UPSTREAM_H

#include "atlas/msg.h"
#include "atlas/net.h"
#include "manager/client/identity.h"

typedef struct at_upstream at_upstream;

typedef struct {
    const char *master;        /* one master's API address */
    const char *id;            /* the manager's */
    int         standby;       /* wait while another instance is active */
    const char *identity_file; /* where it keeps which instance it belongs to; or NULL */
} at_upstream_options;

/* Any of them may call at_upstream_stop. */
typedef struct {
    void (*on_ready)(at_upstream *u, void *ctx); /* subscribed; what the cluster is follows */
    void (*on_message)(at_upstream *u, const at_frame *f, void *ctx);
    void (*on_down)(at_upstream *u, const char *why, void *ctx); /* it connects again */
    /* Refused for good: another instance has taken over from one that does
     * not stand by, or the certificate is blocked. The manager must stop
     * acting. */
    void (*on_fatal)(at_upstream *u, const char *why, void *ctx);
} at_upstream_handlers;

at_upstream       *at_upstream_start(at_net *net, const at_upstream_options *o, const at_upstream_handlers *h, void *ctx, char *why, size_t size);
int                at_upstream_send(at_upstream *u, uint16_t type, uint64_t request, const at_buf *payload);
int                at_upstream_waiting(const at_upstream *u);
const char        *at_upstream_other(const at_upstream *u);
const at_identity *at_upstream_known(const at_upstream *u);
void               at_upstream_stop(at_upstream *u);

#endif
