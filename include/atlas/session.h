/* Atlas sessions: who is on the other end of a connection.
 *
 *   peer                         master
 *    | ---- HELLO (id, epoch) ---> |   on_hello
 *    | <--- WELCOME (epoch) ------ |   at_peer_accept
 *    |  or  REJECT (reason)        |   at_peer_reject
 *
 * HELLO says which version of the language the peer speaks. A master that does
 * not know it refuses, and the peer tries an older one.
 *
 * The transport's rules in net.h apply here too. */
#ifndef ATLAS_SESSION_H
#define ATLAS_SESSION_H

#include "atlas/msg.h"

/* What to tell masters about this program. It must stay. */
void at_session_identify(const at_program *p);

/* ---- master side ---- */

typedef struct at_server at_server;
typedef struct at_peer   at_peer; /* one connected worker or manager */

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

at_server *at_server_start(at_net *net, const char *addr, const at_server_handlers *h, void *ctx);
void       at_server_free(at_server *s);
void       at_server_set_instance(at_server *s, uint64_t instance, uint64_t generation, const at_recovery *chain);
void       at_server_set_masters(at_server *s, const at_master *list, uint32_t n);

int  at_peer_accept(at_peer *p, uint64_t epoch);
void at_peer_reject(at_peer *p, int code, const char *leader, const char *message);
int  at_peer_send(at_peer *p, uint16_t type, uint64_t request_id, const at_buf *payload);

int         at_peer_role(const at_peer *p);
const char *at_peer_id(const at_peer *p);
uint64_t    at_peer_epoch(const at_peer *p);
int         at_peer_standby(const at_peer *p);
int         at_peer_version(const at_peer *p);
void        at_peer_address(const at_peer *p, char *out, size_t size);
void        at_peer_set_data(at_peer *p, void *data);
void       *at_peer_data(const at_peer *p);

const at_program *at_peer_program(const at_peer *p);
const at_conn    *at_peer_conn(const at_peer *p);

/* What HELLO said: which instance of the cluster the peer belongs to, and how
 * many containers a worker has; see docs/recovery.md. */
struct at_instance;
const struct at_instance *at_peer_instance(const at_peer *p);
uint32_t                  at_peer_containers(const at_peer *p);
int                       at_peer_recover(const at_peer *p);
int                       at_peer_with_blocks(const at_peer *p);

/* ---- worker and manager side ---- */

typedef struct at_client at_client;

typedef struct {
    const char *const *masters; /* addresses, tried in turn */
    size_t             nmasters;
    const char        *id;
    uint8_t            role;
    uint64_t           epoch;          /* normally 0: take over from any older instance */
    uint32_t           max_backoff_ms; /* between attempts to connect; 0 = the default */
    /* Wait while another instance is connected, rather than take over; and wait
     * again when one has taken over from us. */
    int standby;
    /* Where we keep which instance of the cluster we belong to, so that only
     * its masters, or those of one that follows it, may lead us; see
     * docs/recovery.md. NULL: anyone may, and nothing is kept. */
    const char *instance_file;
    /* How to make it forget that instance, for when it refuses a master; NULL
     * means --leave. */
    const char *leave;
    /* An admin that is to recover the cluster: a master that does not lead
     * accepts it. */
    int recover;
    /* A master: the instance of the cluster that it belongs to, which it says
     * in HELLO, so that the leader can tell it if it was removed; 0 if it
     * belongs to none yet. It keeps no instance_file. */
    uint64_t instance;
} at_client_options;

/* All but on_master are required. Any of them may call at_client_stop. */
typedef struct {
    void (*on_ready)(at_client *c, void *ctx); /* after every (re)connect */
    void (*on_message)(at_client *c, const at_frame *f, void *ctx);
    void (*on_down)(at_client *c, int reason, void *ctx); /* will reconnect, unless on_fatal follows */
    /* The master refused us for good, e.g. AT_REJECT_FENCED. A fenced instance
     * must stop acting: another one has taken over. */
    void (*on_fatal)(at_client *c, int reject_code, const char *message, void *ctx);
    /* Where managers reach the master that we are connected to: at every
     * connect, before on_ready, and when that changes. That master is the one
     * whose ID is in its certificate, so only with TLS; not while the list of
     * masters lacks it. */
    void (*on_master)(at_client *c, const char *api, void *ctx);
} at_client_handlers;

at_client *at_client_start(at_net *net, const at_client_options *o,
                           const at_client_handlers *h, void *ctx);
void       at_client_stop(at_client *c);
int        at_client_gone(const at_client *c);
void       at_client_free(at_client *c);

int      at_client_send(at_client *c, uint16_t type, uint64_t request_id, const at_buf *payload);
void     at_client_set_containers(at_client *c, uint32_t n);
void     at_client_joined(at_client *c);
void     at_client_set_blocks(at_client *c, const uint8_t *data, size_t len);
uint64_t at_client_epoch(const at_client *c);
int      at_client_version(const at_client *c);
int      at_client_state(const at_client *c);
int      at_client_waiting(const at_client *c);

const char    *at_client_other(const at_client *c);
const at_conn *at_client_conn(const at_client *c);

#endif
