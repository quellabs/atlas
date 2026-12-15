/* Atlas transport: framed messages over TCP, on a single event-loop thread.
 * With certificates (see tls.h) every connection uses mutual TLS. Without them
 * none does, and only programs on the same machine can connect.
 *
 * Rules:
 *  1. Every function and callback runs on the loop thread.
 *  2. A frame's data is valid only during on_frame.
 *  3. at_send copies its data. at_send and at_close never invoke a callback
 *     directly.
 *  4. on_close fires exactly once per connection, and the connection is freed
 *     when it returns. A dial that fails gets on_close without on_open.
 */
#ifndef ATLAS_NET_H
#define ATLAS_NET_H

#include "atlas/tls.h"

#include <stddef.h>
#include <stdint.h>

#define AT_FRAME_HEADER      16u
#define AT_FRAME_MAX_PAYLOAD (1024u * 1024u)

/* Frame types 0x0000-0x00ff belong to the transport; applications use the
 * rest. 0 is invalid. */
#define AT_FRAME_PING      0x0001
#define AT_FRAME_APP_FIRST 0x0100

struct uv_loop_s;
typedef struct at_net  at_net;
typedef struct at_conn at_conn;

typedef struct {
    uint16_t       type;
    uint16_t       flags; /* reserved */
    uint64_t       request_id;
    const uint8_t *data;
    size_t         len;
} at_frame;

enum at_error {
    AT_OK           = 0,
    AT_ERR_INVALID  = -1, /* bad address, type or payload size */
    AT_ERR_NOT_OPEN = -2, /* still connecting, or already closing */
    AT_ERR_SLOW     = -3, /* write queue full; the connection is closing */
    AT_ERR_NOMEM    = -4,
    AT_ERR_IO       = -5,
    AT_ERR_FENCED   = -6, /* a newer instance has taken over this identity */
    AT_ERR_VERSION  = -7, /* the peer speaks another protocol version */
    AT_ERR_INSECURE = -8  /* another machine, and no certificates */
};

enum at_close_reason {
    AT_CLOSE_LOCAL,          /* at_close */
    AT_CLOSE_PEER,           /* the peer closed */
    AT_CLOSE_CONNECT_FAILED, /* dial did not succeed */
    AT_CLOSE_TIMEOUT,        /* the peer went silent */
    AT_CLOSE_SLOW,           /* the peer stopped reading */
    AT_CLOSE_PROTOCOL,       /* the peer sent an invalid frame */
    AT_CLOSE_ERROR,          /* socket or memory error */
    AT_CLOSE_SHUTDOWN,       /* at_net_stop */
    AT_CLOSE_INSECURE,       /* TLS failed, e.g. a certificate was not accepted */
    AT_CLOSE_REASONS
};

const char *at_close_reason_name(int reason);

/* Any handler may be NULL. */
typedef struct {
    void (*on_open)(at_conn *c, void *ctx);
    void (*on_frame)(at_conn *c, const at_frame *f, void *ctx);
    void (*on_close)(at_conn *c, int reason, void *ctx);
} at_handlers;

typedef struct {
    uint32_t ping_ms;    /* ping after this long without sending; 0 = never */
    uint32_t timeout_ms; /* close after this long without receiving; 0 = never */
    size_t   max_queue;  /* close when this many unsent bytes are queued */
    at_tls  *tls;        /* our certificates, freed with the network; NULL = none */
} at_net_options;

at_net_options at_net_defaults(void);

at_net           *at_net_create(const at_net_options *options);
struct uv_loop_s *at_net_loop(at_net *net);
at_tls           *at_net_tls(const at_net *net);
const char       *at_net_cluster(const at_net *net);
void              at_net_run(at_net *net);
void              at_net_stop(at_net *net);
void              at_net_destroy(at_net *net);

struct sockaddr_storage;
int         at_addr_parse(const char *addr, struct sockaddr_storage *out);
int         at_addr_loopback(const struct sockaddr_storage *sa);
int         at_addr_valid(const char *addr);
int         at_addr_allowed(const at_net *net, const char *addr);
int         at_addr_anywhere(const char *addr);
const char *at_addr_advertised(const char *listen, const char *advertise);
int         at_listen(at_net *net, const char *addr, const at_handlers *h, void *ctx);
int         at_dial(at_net *net, const char *addr, const at_handlers *h, void *ctx);

int  at_send(at_conn *c, uint16_t type, uint64_t request_id, const void *data, size_t len);
void at_close(at_conn *c);
void at_close_flush(at_conn *c);

void at_set_deadline(at_conn *c, uint32_t ms);
void at_set_max_payload(at_conn *c, uint32_t max);

void at_pause(at_conn *c);
int  at_resume(at_conn *c);

void  at_conn_set_data(at_conn *c, void *data);
void *at_conn_data(const at_conn *c);

/* From the peer's certificate, or NULL without TLS. */
const char *at_conn_peer_role(const at_conn *c);
const char *at_conn_peer_id(const at_conn *c);
uint64_t    at_conn_peer_made(const at_conn *c);

void at_conn_own_addr(const at_conn *c, char *out, size_t size);
void at_conn_peer_addr(const at_conn *c, char *out, size_t size);

/* Reconnect delay: random in [0, cap], where cap doubles on each call. */
typedef struct {
    uint32_t cap_ms;
    uint32_t max_ms;
} at_backoff;

#define AT_BACKOFF_INIT { 500, 30000 }
uint32_t at_backoff_next(at_backoff *b, uint32_t random);

#endif
