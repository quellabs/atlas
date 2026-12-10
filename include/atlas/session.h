/* Atlas sessions: who is on the other end of a connection.
 *
 *   peer                         master
 *    | ---- HELLO (id, epoch) ---> |   on_hello
 *    | <--- WELCOME (epoch) ------ |   at_peer_accept
 *    |  or  REJECT (reason)        |   at_peer_reject
 *
 * The transport's rules in net.h apply here too. */
#ifndef ATLAS_SESSION_H
#define ATLAS_SESSION_H

#include "atlas/msg.h"

/* ---- master side ---- */

typedef struct at_server at_server;
typedef struct at_peer at_peer; /* one connected agent or scheduler */

/* All are required. */
typedef struct {
    /* Call at_peer_accept or at_peer_reject, now or later. Without an answer
     * the connection closes after about 5 seconds. */
    void (*on_hello)(at_peer *p, uint64_t epoch, void *ctx);
    /* Only after at_peer_accept. */
    void (*on_message)(at_peer *p, const at_frame *f, void *ctx);
    /* Exactly once for every on_hello; the peer is freed when it returns. When
     * a peer reconnects, this may come after the new session is accepted, so
     * compare peers rather than IDs. */
    void (*on_close)(at_peer *p, int reason, void *ctx);
} at_server_handlers;

/* NULL if the address or cluster name is invalid or the port is taken. */
at_server *at_server_start(at_net *net, const char *addr, const char *cluster,
                           const at_server_handlers *h, void *ctx);
/* Call after at_net_destroy. */
void at_server_free(at_server *s);

/* Disconnects any older session with the same role and ID. Returns
 * AT_ERR_FENCED, and rejects this peer, if a newer one is connected. */
int at_peer_accept(at_peer *p, uint64_t epoch);
/* `leader` and `message` may be NULL. Also ends an accepted session. */
void at_peer_reject(at_peer *p, int code, const char *leader, const char *message);
int at_peer_send(at_peer *p, uint16_t type, uint64_t request_id, const at_buf *payload);

int at_peer_role(const at_peer *p);
const char *at_peer_id(const at_peer *p);
uint64_t at_peer_epoch(const at_peer *p); /* 0 until accepted */
void at_peer_set_data(at_peer *p, void *data);
void *at_peer_data(const at_peer *p);

/* ---- agent and scheduler side ---- */

typedef struct at_client at_client;

typedef struct {
    const char *const *masters; /* addresses, tried in turn */
    size_t nmasters;
    const char *cluster;
    const char *id;
    uint8_t role;
    uint64_t epoch; /* normally 0: take over from any older instance */
} at_client_options;

/* All are required. Any of them may call at_client_stop. */
typedef struct {
    void (*on_ready)(at_client *c, void *ctx); /* after every (re)connect */
    void (*on_message)(at_client *c, const at_frame *f, void *ctx);
    void (*on_down)(at_client *c, int reason, void *ctx); /* will reconnect, unless on_fatal follows */
    /* The master refused us for good, e.g. AT_REJECT_FENCED. A fenced instance
     * must stop acting: another one has taken over. */
    void (*on_fatal)(at_client *c, int reject_code, const char *message, void *ctx);
} at_client_handlers;

/* Connects, and keeps reconnecting. NULL if an option is invalid. */
at_client *at_client_start(at_net *net, const at_client_options *o,
                           const at_client_handlers *h, void *ctx);
/* Disconnects; no callbacks follow. Call before at_net_destroy. */
void at_client_stop(at_client *c);
/* Call after at_net_destroy. */
void at_client_free(at_client *c);

int at_client_send(at_client *c, uint16_t type, uint64_t request_id, const at_buf *payload);
uint64_t at_client_epoch(const at_client *c);

#endif
