#include "names/server.h"

#include "core/util.h"

#include <stdlib.h>
#include <string.h>

#define QUESTION_MAX 1232 /* larger ones do not exist in practice */
#define PACKET_MAX   4096
#define LOOKUPS_MAX  512
#define STREAMS_MAX  64
#define TRY_MS       400   /* until the next server is asked; programs wait a second for us */
#define TRIES        6     /* after which nobody waits any more */
#define STREAM_MS    10000 /* how long a TCP connection may take */

/* A question that came by UDP and was passed on. Each has a socket of its own,
 * so with a port that others cannot guess (RFC 5452). */
typedef struct lookup {
    struct lookup     *next;
    uv_udp_t           udp;
    uv_timer_t         timer;
    int                handles, closing;
    struct sockaddr_in from;
    uint8_t            packet[QUESTION_MAX];
    size_t             len;
    at_dns_question    q;
    uint8_t            id[2], own_id[2]; /* what the asker calls it, and what we do */
    size_t             server;
    int                tries;
} lookup;

/* One that came by TCP. */
typedef struct stream {
    struct stream *next;
    uv_tcp_t       client, server;
    uv_timer_t     timer;
    uv_connect_t   connect;
    int            handles, closing;
    uint8_t        in[QUESTION_MAX + 2]; /* the length comes first */
    size_t         len;
    int            asked;
} stream;

/* Bytes being sent. */
typedef struct {
    uv_write_t req;
    uint8_t   *data;
    int        last; /* then close the connection */
} sending;

static at_dns_host host;
static uv_udp_t    udp;
static uv_tcp_t    tcp;
static lookup     *lookups;
static size_t      nlookups;
static stream     *streams;
static size_t      nstreams;
static size_t      preferred; /* the server that answered last */

/**
 * Makes room for what arrives.
 * @param handle  not used
 * @param size    not used
 * @param buf     set to the room
 */
static void on_alloc(uv_handle_t *handle, size_t size, uv_buf_t *buf) {
    (void)handle;
    (void)size;
    *buf = uv_buf_init(at_xcalloc(1, PACKET_MAX), PACKET_MAX);
}

/**
 * Sends a packet. If that fails it is lost, as any packet may be.
 * @param from  the socket
 * @param to    whom it is for
 * @param data  the packet
 * @param len   its length
 */
static void send_packet(uv_udp_t *from, const struct sockaddr_in *to, const uint8_t *data, size_t len) {
    uv_buf_t b = uv_buf_init((char *)(uintptr_t)data, (unsigned)len);
    uv_udp_try_send(from, &b, 1, (const struct sockaddr *)to);
}

/**
 * Checks whether two addresses are the same.
 * @param a  one
 * @param b  the other
 * @return   nonzero if they are
 */
static int same(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
}

/* ---- passing on ---- */

/**
 * Called when one of the handles of a lookup has closed.
 * @param h  the handle
 */
static void on_lookup_closed(uv_handle_t *h) {
    lookup *l = h->data;
    if (--l->handles) {
        return;
    }

    /* Both have closed: take it out of the list. */
    lookup **at = &lookups;
    while (*at != l) {
        at = &(*at)->next;
    }
    *at = l->next;
    nlookups--;
    free(l);
}

/**
 * Ends a lookup.
 * @param l  the lookup
 */
static void end_lookup(lookup *l) {
    if (l->closing) {
        return;
    }
    l->closing = 1;
    uv_close((uv_handle_t *)&l->udp, on_lookup_closed);
    uv_close((uv_handle_t *)&l->timer, on_lookup_closed);
}

/**
 * Asks a server. Called again when it does not answer: then it is the turn of
 * the next one.
 * @param timer  the lookup's timer
 */
static void on_try(uv_timer_t *timer) {
    lookup *l = timer->data;
    if (l->tries++ < TRIES) {
        send_packet(&l->udp, &host.forward[l->server % host.nforward], l->packet, l->len);
        l->server++;
        return;
    }

    uint8_t out[AT_DNS_ANSWER];
    memcpy(l->packet, l->id, 2);
    size_t len = at_dns_answer(out, l->packet, &l->q, AT_DNS_FAILED, 0, NULL, 0);
    send_packet(&udp, &l->from, out, len);
    end_lookup(l);
}

/**
 * Called when a server has answered, or someone pretends to be one.
 * @param handle  the lookup's socket
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 * @param from    who sent them
 * @param flags   not used
 */
static void on_answer(uv_udp_t *handle, ssize_t nread, const uv_buf_t *buf, const struct sockaddr *from, unsigned flags) {
    (void)flags;
    lookup  *l    = handle->data;
    uint8_t *data = (uint8_t *)buf->base;
    if (nread >= (ssize_t)l->q.end && from && from->sa_family == AF_INET) {
        /* Which of the servers sent it, if any. */
        size_t i = 0;
        while (i < host.nforward && !same((const struct sockaddr_in *)from, &host.forward[i])) {
            i++;
        }

        /* It is the answer if it has our ID, is an answer, and repeats the
         * question. The first one is passed on, with the asker's ID. */
        int right = memcmp(data, l->own_id, 2) == 0 && (data[2] & 0x80) && memcmp(data + AT_DNS_HEADER, l->packet + AT_DNS_HEADER, l->q.end - AT_DNS_HEADER) == 0;
        if (!l->closing && i < host.nforward && right) {
            memcpy(data, l->id, 2);
            send_packet(&udp, &l->from, data, (size_t)nread);
            preferred = i;
            end_lookup(l);
        }
    }
    free(buf->base);
}

/**
 * Checks whether a question has come back to us: the server that we passed it
 * on to passes it on to us.
 * @param from  who asks
 * @param q     what
 * @return      nonzero if so
 */
static int goes_round(const struct sockaddr_in *from, const at_dns_question *q) {
    int is_server = 0;
    for (size_t i = 0; i < host.nforward; i++) {
        is_server |= host.forward[i].sin_addr.s_addr == from->sin_addr.s_addr;
    }
    for (const lookup *l = lookups; is_server && l; l = l->next) {
        if (l->q.type == q->type && strcmp(l->q.name, q->name) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Passes on a question that came by UDP.
 * @param from    who asks
 * @param packet  the packet
 * @param len     its length
 * @param q       the question in it
 */
static void look_up(const struct sockaddr_in *from, const uint8_t *packet, size_t len, const at_dns_question *q) {
    if (!host.nforward || nlookups == LOOKUPS_MAX || goes_round(from, q)) {
        return;
    }

    lookup *l = at_xcalloc(1, sizeof *l);
    if (uv_udp_init(host.loop, &l->udp) != 0) {
        free(l);
        return;
    }

    /* It stays in the list until both of its handles have closed. */
    uv_timer_init(host.loop, &l->timer);
    l->udp.data   = l;
    l->timer.data = l;
    l->handles    = 2;
    l->next       = lookups;
    lookups       = l;
    nlookups++;

    uint64_t random = at_random64();
    l->from         = *from;
    l->len          = len;
    l->q            = *q;
    l->server       = preferred;
    memcpy(l->packet, packet, len);

    /* The servers get the question with a random ID of our own, so that
     * someone who pretends to be one cannot guess it; the asker gets theirs
     * back in the answer. */
    memcpy(l->id, packet, 2);
    memcpy(l->own_id, &random, 2);
    memcpy(l->packet, l->own_id, 2);

    struct sockaddr_in any;
    uv_ip4_addr("0.0.0.0", 0, &any);
    if (uv_udp_bind(&l->udp, (const struct sockaddr *)&any, 0) != 0 || uv_udp_recv_start(&l->udp, on_alloc, on_answer) != 0) {
        end_lookup(l);
        return;
    }
    uv_timer_start(&l->timer, on_try, 0, TRY_MS);
}

/**
 * Called when a packet has arrived.
 * @param handle  the socket
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 * @param from    who sent them
 * @param flags   not used
 */
static void on_packet(uv_udp_t *handle, ssize_t nread, const uv_buf_t *buf, const struct sockaddr *from, unsigned flags) {
    (void)flags;
    const struct sockaddr_in *who    = (const struct sockaddr_in *)from;
    const uint8_t            *packet = (const uint8_t *)buf->base;
    at_dns_question           q;

    /* Others get no answer at all, so that nobody can use us to annoy someone
     * else. */
    if (nread > 0 && nread <= QUESTION_MAX && from && from->sa_family == AF_INET && host.allowed((const uint8_t *)&who->sin_addr) && at_dns_read(packet, (size_t)nread, &q)) {
        uint8_t out[AT_DNS_ANSWER];
        size_t  len = host.answer(out, packet, &q);
        if (len) {
            send_packet(handle, who, out, len);
        } else {
            look_up(who, packet, (size_t)nread, &q);
        }
    }
    free(buf->base);
}

/* ---- by TCP ---- */

/**
 * Called when one of the handles of a stream has closed.
 * @param h  the handle
 */
static void on_stream_closed(uv_handle_t *h) {
    stream *s = h->data;
    if (--s->handles) {
        return;
    }

    /* All have closed: take it out of the list. */
    stream **at = &streams;
    while (*at != s) {
        at = &(*at)->next;
    }
    *at = s->next;
    nstreams--;
    free(s);
}

/**
 * Closes a stream.
 * @param s  the stream
 */
static void end_stream(stream *s) {
    if (s->closing) {
        return;
    }
    s->closing = 1;
    uv_close((uv_handle_t *)&s->client, on_stream_closed);
    uv_close((uv_handle_t *)&s->server, on_stream_closed);
    uv_close((uv_handle_t *)&s->timer, on_stream_closed);
}

/**
 * Closes a stream that takes too long.
 * @param timer  its timer
 */
static void on_stream_timer(uv_timer_t *timer) {
    end_stream(timer->data);
}

/**
 * Called when bytes have been sent, or could not be.
 * @param req     the sending
 * @param status  0, or an error
 */
static void on_sent(uv_write_t *req, int status) {
    sending *w = req->data;
    if (status < 0 || w->last) {
        end_stream(req->handle->data);
    }
    free(w->data);
    free(w);
}

/**
 * Sends bytes over a stream.
 * @param s     the stream
 * @param to    its client or its server
 * @param data  the bytes
 * @param len   how many
 * @param last  nonzero to close the stream then
 */
static void send_bytes(stream *s, uv_tcp_t *to, const uint8_t *data, size_t len, int last) {
    /* The bytes have to last until they are sent, so it sends a copy. */
    sending *w  = at_xcalloc(1, sizeof *w);
    w->data     = at_xcalloc(1, len);
    w->last     = last;
    w->req.data = w;
    memcpy(w->data, data, len);

    uv_buf_t b = uv_buf_init((char *)w->data, (unsigned)len);
    if (uv_write(&w->req, (uv_stream_t *)to, &b, 1, on_sent) != 0) {
        free(w->data);
        free(w);
        end_stream(s);
    }
}

/**
 * Called when the server has sent something: it is for the client.
 * @param handle  the server
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 */
static void on_server_read(uv_stream_t *handle, ssize_t nread, const uv_buf_t *buf) {
    stream *s = handle->data;
    if (nread < 0) {
        end_stream(s);
    } else if (nread > 0 && !s->closing) {
        send_bytes(s, &s->client, (const uint8_t *)buf->base, (size_t)nread, 0);
    }
    free(buf->base);
}

/**
 * Called when connected to a server, or if that failed.
 * @param req     the stream's request
 * @param status  0, or an error
 */
static void on_server(uv_connect_t *req, int status) {
    stream *s = req->data;
    if (s->closing) {
        return;
    }
    if (status < 0 || uv_read_start((uv_stream_t *)&s->server, on_alloc, on_server_read) != 0) {
        end_stream(s);
        return;
    }
    send_bytes(s, &s->server, s->in, s->len, 0);
}

/**
 * Handles the question of a stream, once it is complete.
 * @param s  the stream
 */
static void handle_question(stream *s) {
    size_t          len = s->len >= 2 ? (size_t)s->in[0] << 8 | s->in[1] : 0;
    at_dns_question q;
    uint8_t         out[AT_DNS_ANSWER + 2];
    if (s->asked || s->len < 2 || (len <= QUESTION_MAX && s->len < len + 2)) {
        return;
    }

    /* It is complete: whatever the client sends after it is ignored. */
    s->asked = 1;
    s->len   = len + 2;
    if (len > QUESTION_MAX || !at_dns_read(s->in + 2, len, &q)) {
        end_stream(s);
        return;
    }

    size_t size = host.answer(out + 2, s->in + 2, &q);
    if (size) {
        out[0] = (uint8_t)(size >> 8);
        out[1] = (uint8_t)size;
        send_bytes(s, &s->client, out, size + 2, 1);
        return;
    }

    /* Not about us: the client talks with a server that knows all other names. */
    s->connect.data = s;
    if (!host.nforward || uv_tcp_connect(&s->connect, &s->server, (const struct sockaddr *)&host.forward[preferred], on_server) != 0) {
        end_stream(s);
    }
}

/**
 * Called when the client has sent something.
 * @param handle  the client
 * @param nread   how many bytes, or an error if negative
 * @param buf     the bytes
 */
static void on_client_read(uv_stream_t *handle, ssize_t nread, const uv_buf_t *buf) {
    stream *s = handle->data;
    if (nread < 0) {
        end_stream(s);
    } else if (!s->asked) {
        size_t room = sizeof s->in - s->len;
        size_t n    = (size_t)nread < room ? (size_t)nread : room;
        memcpy(s->in + s->len, buf->base, n);
        s->len += n;

        handle_question(s);
    }
    free(buf->base);
}

/**
 * Checks whether a client may ask us things.
 * @param s  the stream
 * @return   nonzero if so
 */
static int is_allowed(const stream *s) {
    struct sockaddr_storage sa;
    int                     len = sizeof sa;
    return uv_tcp_getpeername(&s->client, (struct sockaddr *)&sa, &len) == 0 && sa.ss_family == AF_INET && host.allowed((const uint8_t *)&((const struct sockaddr_in *)&sa)->sin_addr);
}

/**
 * Called when someone connects.
 * @param server  the socket
 * @param status  0, or an error
 */
static void on_client(uv_stream_t *server, int status) {
    if (status < 0) {
        return;
    }

    stream *s = at_xcalloc(1, sizeof *s);
    uv_tcp_init(host.loop, &s->client);
    uv_tcp_init(host.loop, &s->server);
    uv_timer_init(host.loop, &s->timer);

    /* It stays in the list until all three of its handles have closed. */
    s->client.data = s;
    s->server.data = s;
    s->timer.data  = s;
    s->handles     = 3;
    s->next        = streams;
    streams        = s;
    nstreams++;

    /* It has to be accepted to be refused. */
    if (uv_accept(server, (uv_stream_t *)&s->client) != 0 || nstreams > STREAMS_MAX || !is_allowed(s) || uv_read_start((uv_stream_t *)&s->client, on_alloc, on_client_read) != 0) {
        end_stream(s);
        return;
    }
    uv_timer_start(&s->timer, on_stream_timer, STREAM_MS, 0);
}

/* ---- starting and stopping ---- */

/**
 * Starts the server.
 * @param h  its host
 * @return   0, or an error of libuv's
 */
int at_dns_start(const at_dns_host *h) {
    const struct sockaddr *address = (const struct sockaddr *)&host.listen;
    host                           = *h;
    preferred                      = 0;
    uv_udp_init(host.loop, &udp);
    uv_tcp_init(host.loop, &tcp);

    int r = uv_udp_bind(&udp, address, 0);
    r     = r ? r : uv_tcp_bind(&tcp, address, 0);
    r     = r ? r : uv_listen((uv_stream_t *)&tcp, STREAMS_MAX, on_client);
    return r ? r : uv_udp_recv_start(&udp, on_alloc, on_packet);
}

/**
 * Stops the server.
 */
void at_dns_stop(void) {
    uv_close((uv_handle_t *)&udp, NULL);
    uv_close((uv_handle_t *)&tcp, NULL);
    for (lookup *l = lookups; l; l = l->next) {
        end_lookup(l);
    }
    for (stream *s = streams; s; s = s->next) {
        end_stream(s);
    }
}
