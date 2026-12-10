/* Atlas transport: framed messages over TCP, on a single event-loop thread.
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

#include <stddef.h>
#include <stdint.h>

#define AT_FRAME_HEADER 16u
#define AT_FRAME_MAX_PAYLOAD (1024u * 1024u)

/* Frame types 0x0000-0x00ff belong to the transport; applications use the
 * rest. 0 is invalid. */
#define AT_FRAME_PING 0x0001
#define AT_FRAME_APP_FIRST 0x0100

struct uv_loop_s;
typedef struct at_net at_net;
typedef struct at_conn at_conn;

typedef struct {
    uint16_t type;
    uint16_t flags; /* reserved */
    uint64_t request_id;
    const uint8_t *data;
    size_t len;
} at_frame;

enum at_error {
    AT_OK = 0,
    AT_ERR_INVALID = -1,  /* bad address, type or payload size */
    AT_ERR_NOT_OPEN = -2, /* still connecting, or already closing */
    AT_ERR_SLOW = -3,     /* write queue full; the connection is closing */
    AT_ERR_NOMEM = -4,
    AT_ERR_IO = -5,
    AT_ERR_FENCED = -6, /* a newer instance has taken over this identity */
    AT_ERR_VERSION = -7 /* the peer speaks another protocol version */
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
    size_t max_queue;    /* close when this many unsent bytes are queued */
} at_net_options;
at_net_options at_net_defaults(void); /* 5 s, 15 s, 8 MiB */

/* NULL options mean the defaults. */
at_net *at_net_create(const at_net_options *options);
/* The libuv loop, for adding your own timers and handles. */
struct uv_loop_s *at_net_loop(at_net *net);
void at_net_run(at_net *net);
/* Closes every connection and listener and makes at_net_run return. */
void at_net_stop(at_net *net);
/* Stops, waits for every on_close, then frees. Close your own libuv handles
 * first. Must not be called from a callback. */
void at_net_destroy(at_net *net);

/* Addresses are numeric: "127.0.0.1:7400" or "[::1]:7400". The handlers struct
 * is copied. If at_dial returns an error, no callback fires. */
int at_addr_valid(const char *addr);
int at_listen(at_net *net, const char *addr, const at_handlers *h, void *ctx);
int at_dial(at_net *net, const char *addr, const at_handlers *h, void *ctx);

int at_send(at_conn *c, uint16_t type, uint64_t request_id, const void *data, size_t len);
/* Frames still queued are dropped. */
void at_close(at_conn *c);
/* Delivers queued frames first, for up to 2 seconds. Nothing more can be sent,
 * and nothing more is received. */
void at_close_flush(at_conn *c);

/* Closes the connection unless this is called again within ms. 0 cancels.
 * Accurate to about a second. */
void at_set_deadline(at_conn *c, uint32_t ms);
/* Lowers the largest payload accepted from this peer. */
void at_set_max_payload(at_conn *c, uint32_t max);

/* Stop or resume reading. The silence timeout is suspended while paused. */
void at_pause(at_conn *c);
int at_resume(at_conn *c);

void at_conn_set_data(at_conn *c, void *data);
void *at_conn_data(const at_conn *c);

/* Reconnect delay: random in [0, cap], where cap doubles on each call. */
typedef struct {
    uint32_t cap_ms;
    uint32_t max_ms;
} at_backoff;
#define AT_BACKOFF_INIT { 500, 30000 }
uint32_t at_backoff_next(at_backoff *b, uint32_t random);

#endif
