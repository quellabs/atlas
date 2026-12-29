#include "atlas/session.h"

#include "core/util.h"
#include "net/block.h"
#include "net/instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define HANDSHAKE_MS      5000
#define HANDSHAKE_PAYLOAD AT_FRAME_MAX_PAYLOAD /* until a peer is accepted; HELLO has a chain, and may have blocks */
#define MAX_REDIRECTS     3                    /* in a row, before backing off */
#define ADDR_MAX          63

static at_program self; /* this program */

/**
 * Sets what to tell masters about this program.
 * @param p  the program, which must stay
 */
void at_session_identify(const at_program *p) {
    self = *p;
}

/* ---- master side ---- */

enum peer_state {
    P_HELLO,
    P_PENDING,
    P_READY,
    P_DONE
};

struct at_peer {
    at_server      *server;
    at_conn        *conn;
    at_peer        *prev, *next;
    enum peer_state state;
    int             announced; /* on_hello was called, so on_close must be too */
    uint8_t         role;
    char            id[AT_ID_MAX + 1];
    uint64_t        epoch;
    int             standby;
    int             version; /* of the language it speaks */
    at_program      program; /* which it runs */
    char            release[AT_ID_MAX + 1], platform[AT_ID_MAX + 1];
    at_instance     instance;    /* that it belongs to, as it says */
    uint32_t        containers;  /* as it says */
    int             recover;     /* an admin that is to recover the cluster */
    int             with_blocks; /* a worker whose hello brought the blocks it keeps */
    void           *data;
};

struct at_server {
    at_server_handlers h;
    void              *ctx;
    at_peer           *peers;
    at_instance        instance; /* what WELCOME tells */
    at_buf             encoded;  /* the masters, as sent when they change */
    at_arena           arena;    /* owns list */
    at_master_list     list;     /* the masters, for WELCOME */
};

/**
 * Called when a connection is accepted: waits for it to say hello.
 * @param c    the connection
 * @param ctx  the server
 */
static void srv_open(at_conn *c, void *ctx) {
    at_server *s = ctx;
    at_peer   *p = calloc(1, sizeof *p);
    if (!p) {
        at_close(c);
        return;
    }

    /* It goes first in the list of peers. */
    p->server = s;
    p->conn   = c;
    p->next   = s->peers;
    if (p->next) {
        p->next->prev = p;
    }
    s->peers = p;

    /* It has HANDSHAKE_MS to say hello. */
    at_conn_set_data(c, p);
    at_set_deadline(c, HANDSHAKE_MS);
    at_set_max_payload(c, HANDSHAKE_PAYLOAD);
}

/**
 * Checks a peer's hello against its certificate. An admin's ID does not
 * matter: it is different every time.
 * @param c  the connection
 * @param m  the hello
 * @return   nonzero if it may connect
 */
static int authorized(const at_conn *c, const at_hello *m) {
    static const char *const roles[] = { [AT_ROLE_WORKER] = "worker", [AT_ROLE_MANAGER] = "manager", [AT_ROLE_ADMIN] = "admin", [AT_ROLE_MASTER] = "master" };
    const char              *role    = at_conn_peer_role(c);
    if (!role) {
        return 1; /* on this machine, without TLS */
    }
    return strcmp(role, roles[m->role]) == 0 && (m->role == AT_ROLE_ADMIN || strcmp(at_conn_peer_id(c), m->id) == 0);
}

/**
 * Remembers what a peer has said about itself.
 * @param p  the peer
 * @param m  its hello
 */
static void note_hello(at_peer *p, const at_hello *m) {
    p->role    = m->role;
    p->standby = m->standby;
    p->version = m->version;
    p->program = m->program;
    snprintf(p->id, sizeof p->id, "%s", m->id);

    /* The hello's text lives only as long as its arena: the peer keeps
     * copies. */
    snprintf(p->release, sizeof p->release, "%s", m->program.release ? m->program.release : "");
    snprintf(p->platform, sizeof p->platform, "%s", m->program.platform ? m->program.platform : "");
    p->program.release  = p->release;
    p->program.platform = p->platform;

    p->containers  = m->containers;
    p->recover     = m->recover;
    p->with_blocks = m->with_blocks;
    at_instance_set(&p->instance, m->instance, m->generation, m->from, m->chain);

    /* Its blocks are kept encoded; none if they cannot be. */
    p->instance.blocks.len = 0;
    if (m->blocks.nblocks && at_encode_block_set(&p->instance.blocks, &m->blocks) != AT_OK) {
        p->instance.blocks.len = 0;
    }
}

/**
 * Answers a peer's hello: refuses it, or lets the server decide whether to
 * accept it.
 * @param p  the peer
 * @param r  how decoding the hello went: AT_OK or an error
 * @param m  the hello, if r is AT_OK
 */
static void answer_hello(at_peer *p, int r, const at_hello *m) {
    at_server *s = p->server;
    if (r == AT_ERR_VERSION) {
        at_peer_reject(p, AT_REJECT_VERSION, NULL, "this Atlas and that master have versions that cannot work together");
        return;
    }

    /* A frame that is not a valid hello gets no answer. */
    if (r != AT_OK) {
        p->state = P_DONE;
        at_close(p->conn);
        return;
    }
    if (!authorized(p->conn, m)) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "the certificate is for another role or ID");
        return;
    }

    p->state     = P_PENDING;
    p->announced = 1;
    note_hello(p, m);
    s->h.on_hello(p, m->epoch, s->ctx);
}

/**
 * Handles the first frame from a peer, which must be HELLO.
 * @param p  the peer
 * @param f  the frame
 */
static void handle_hello(at_peer *p, const at_frame *f) {
    at_arena arena = { 0 };
    at_hello m;
    int      r = f->type == AT_MSG_HELLO ? at_decode_hello(&arena, f->data, f->len, &m) : AT_ERR_INVALID;
    answer_hello(p, r, &m);
    at_arena_free(&arena);
}

/**
 * Handles a frame from a peer.
 * @param c    the connection
 * @param f    the frame
 * @param ctx  the server
 */
static void srv_frame(at_conn *c, const at_frame *f, void *ctx) {
    at_peer *p = at_conn_data(c);
    if (!p) {
        return;
    }

    if (p->state == P_HELLO) {
        handle_hello(p, f);
        return;
    }
    if (p->state == P_READY && f->type >= AT_MSG_APP_FIRST) {
        at_server *s = ctx;
        s->h.on_message(p, f, s->ctx);
        return;
    }

    p->state = P_DONE; /* spoke out of turn */
    at_close(c);
}

/**
 * Called when a peer's connection has closed.
 * @param c       the connection
 * @param reason  why, an at_close_reason
 * @param ctx     the server
 */
static void srv_close(at_conn *c, int reason, void *ctx) {
    at_server *s = ctx;
    at_peer   *p = at_conn_data(c);
    if (!p) {
        return;
    }

    /* It leaves the list of peers. */
    if (p->prev) {
        p->prev->next = p->next;
    } else {
        s->peers = p->next;
    }
    if (p->next) {
        p->next->prev = p->prev;
    }

    /* Only a peer that the server heard of is said to be gone. */
    p->state = P_DONE;
    if (p->announced) {
        s->h.on_close(p, reason, s->ctx);
    }
    at_instance_free(&p->instance);
    free(p);
}

/**
 * Starts accepting peers.
 * @param net      the network
 * @param addr  the address to listen on
 * @param h     the callbacks, which are copied
 * @param ctx   passed to them
 * @return      the server, or NULL if the address is invalid or the port is
 *              taken
 */
at_server *at_server_start(at_net *net, const char *addr, const at_server_handlers *h, void *ctx) {
    static const at_handlers handlers = { srv_open, srv_frame, srv_close };
    at_server               *s        = calloc(1, sizeof *s);
    if (!s) {
        return NULL;
    }

    s->h   = *h;
    s->ctx = ctx;
    if (at_listen(net, addr, &handlers, s) != AT_OK) {
        free(s);
        return NULL;
    }
    return s;
}

/**
 * Frees a server. Call it after at_net_destroy.
 * @param s  the server
 */
void at_server_free(at_server *s) {
    if (!s) {
        return;
    }
    at_instance_free(&s->instance);
    at_buf_free(&s->encoded);
    at_arena_free(&s->arena);
    free(s);
}

/**
 * Sets the masters of the cluster, which peers are told when they are
 * accepted. If they changed, those that are accepted already are told now.
 * @param s     the server
 * @param list  the masters, which are copied
 * @param n     how many
 */
void at_server_set_masters(at_server *s, const at_master *list, uint32_t n) {
    at_master_list m = { 0, (at_master *)(uintptr_t)list, n };
    at_buf         b = { 0 };
    if (at_encode_master_list(&b, &m) != AT_OK || (b.len == s->encoded.len && memcmp(b.data, s->encoded.data, b.len) == 0)) {
        at_buf_free(&b);
        return;
    }

    at_buf_free(&s->encoded);
    at_arena_free(&s->arena);
    s->encoded = b;
    if (at_decode_master_list(&s->arena, b.data, b.len, &s->list) != AT_OK) {
        at_die("cannot decode the list of masters");
    }

    /* Peers that are accepted already get the new list now. */
    for (at_peer *p = s->peers; p; p = p->next) {
        if (p->state != P_READY) {
            continue;
        }
        at_send(p->conn, AT_MSG_NEW_LIST, 0, b.data, b.len);
    }
}

/**
 * Sets the instance of the cluster that peers are told when they are
 * accepted.
 * @param s           the server
 * @param instance    the instance
 * @param generation  how many recoveries it has had
 * @param chain       one statement for each, which are copied
 */
void at_server_set_instance(at_server *s, uint64_t instance, uint64_t generation, const at_recovery *chain) {
    at_instance_set(&s->instance, instance, generation, 0, chain);
}

/**
 * Refuses a peer, or ends its session, and tells it why.
 * @param p        the peer
 * @param code     an at_reject_code
 * @param leader   the leader's address, or NULL
 * @param message  the reason in words, or NULL
 */
void at_peer_reject(at_peer *p, int code, const char *leader, const char *message) {
    if (p->state == P_DONE) {
        return;
    }

    /* What is sent goes out before the connection closes. */
    p->state    = P_DONE;
    at_reject m = { (uint8_t)code, leader, message };
    at_buf    b = { 0 };
    if (at_encode_reject(&b, &m) == AT_OK) {
        at_send(p->conn, AT_MSG_REJECT, 0, b.data, b.len);
    }
    at_buf_free(&b);
    at_close_flush(p->conn);
}

/**
 * Sends a peer WELCOME, which tells it its epoch, the instance of the cluster
 * and the masters.
 * @param p      the peer
 * @param epoch  the epoch it is granted
 * @return       AT_OK or an error
 */
static int send_welcome(at_peer *p, uint64_t epoch) {
    const at_instance    *in   = &p->server->instance;
    const at_master_list *list = &p->server->list;
    at_welcome            m    = { epoch, AT_STATE_VERSION, in->instance, in->generation, in->chain, in->nchain, list->masters, list->nmasters };
    at_buf                b    = { 0 };
    int                   r    = at_encode_welcome(&b, &m);

    if (r == AT_OK) {
        r = at_send(p->conn, AT_MSG_WELCOME, 0, b.data, b.len);
    }
    at_buf_free(&b);
    return r;
}

/**
 * Accepts a peer that said hello. Disconnects any older session with the same
 * role and ID.
 * @param p      the peer
 * @param epoch  the epoch it is granted
 * @return       AT_OK or an error; AT_ERR_FENCED if a newer instance is
 *               connected, in which case this peer is rejected
 */
int at_peer_accept(at_peer *p, uint64_t epoch) {
    if (p->state != P_PENDING) {
        return AT_ERR_NOT_OPEN;
    }
    if (epoch == 0) {
        return AT_ERR_INVALID;
    }

    /* An older session of the same role and ID. */
    at_peer *older = NULL;
    for (at_peer *o = p->server->peers; o; o = o->next) { /* at most one is ready */
        if (o->state != P_READY || o->role != p->role || strcmp(o->id, p->id) != 0) {
            continue;
        }
        older = o;
    }

    /* The session with the newer epoch stays. */
    if (older && older->epoch > epoch) {
        at_peer_reject(p, AT_REJECT_FENCED, NULL, "a newer instance is connected");
        return AT_ERR_FENCED;
    }
    if (older && older->epoch < epoch) {
        at_peer_reject(older, AT_REJECT_FENCED, NULL, "a newer instance has taken over");
    } else if (older) {
        /* The same instance reconnected before we noticed it was gone. */
        older->state = P_DONE;
        at_close(older->conn);
    }

    int r = send_welcome(p, epoch);
    if (r != AT_OK) {
        p->state = P_DONE;
        at_close(p->conn);
        return r;
    }

    /* The handshake is over: no deadline, and frames up to the largest
     * payload. */
    p->state = P_READY;
    p->epoch = epoch;
    at_set_deadline(p->conn, 0);
    at_set_max_payload(p->conn, AT_FRAME_MAX_PAYLOAD);
    return AT_OK;
}

/**
 * Sends a message to an accepted peer.
 * @param p           the peer
 * @param type        the message type
 * @param request_id  the request ID
 * @param payload     the encoded message
 * @return            AT_OK or an error
 */
int at_peer_send(at_peer *p, uint16_t type, uint64_t request_id, const at_buf *payload) {
    if (p->state != P_READY) {
        return AT_ERR_NOT_OPEN;
    }
    if (type < AT_MSG_APP_FIRST) {
        return AT_ERR_INVALID;
    }
    return at_send(p->conn, type, request_id, payload->data, payload->len);
}

/**
 * Tells what kind of peer this is.
 * @param p  the peer
 * @return   an at_role
 */
int at_peer_role(const at_peer *p) {
    return p->role;
}

/**
 * Tells a peer's ID.
 * @param p  the peer
 * @return   the ID
 */
const char *at_peer_id(const at_peer *p) {
    return p->id;
}

/**
 * Tells a peer's epoch.
 * @param p  the peer
 * @return   the epoch, or 0 until it is accepted
 */
uint64_t at_peer_epoch(const at_peer *p) {
    return p->epoch;
}

/**
 * Returns the connection of a peer.
 * @param p  the peer
 * @return   the connection
 */
const at_conn *at_peer_conn(const at_peer *p) {
    return p->conn;
}

/**
 * Tells the address of a peer.
 * @param p     the peer
 * @param out   set to the address, without a port
 * @param size  room in out
 */
void at_peer_address(const at_peer *p, char *out, size_t size) {
    at_conn_peer_addr(p->conn, out, size);
}

/**
 * Tells whether a peer would rather wait than take over from another.
 * @param p  the peer
 * @return   nonzero if so
 */
int at_peer_standby(const at_peer *p) {
    return p->standby;
}

/**
 * Tells which language a peer speaks.
 * @param p  the peer
 * @return   its version
 */
int at_peer_version(const at_peer *p) {
    return p->version;
}

/**
 * Tells which instance of the cluster a peer says that it belongs to, and
 * which one it came from. Only its chain has been checked, by nobody.
 * @param p  the peer
 * @return   what it said
 */
const at_instance *at_peer_instance(const at_peer *p) {
    return &p->instance;
}

/**
 * Tells how many Atlas containers a worker said that it has.
 * @param p  the peer
 * @return   how many
 */
uint32_t at_peer_containers(const at_peer *p) {
    return p->containers;
}

/**
 * Tells whether an admin has come to recover the cluster.
 * @param p  the peer
 * @return   nonzero if so
 */
int at_peer_recover(const at_peer *p) {
    return p->recover;
}

/**
 * Tells whether a worker's hello brought the blocks it keeps: then what it
 * says is complete for a recovery, also if it keeps none.
 * @param p  the peer
 * @return   nonzero if so
 */
int at_peer_with_blocks(const at_peer *p) {
    return p->with_blocks;
}

/**
 * Tells which program a peer runs.
 * @param p  the peer
 * @return   the program, as far as HELLO tells
 */
const at_program *at_peer_program(const at_peer *p) {
    return &p->program;
}

/**
 * Attaches the application's own data to a peer.
 * @param p     the peer
 * @param data  the data
 */
void at_peer_set_data(at_peer *p, void *data) {
    p->data = data;
}

/**
 * Returns the application's own data.
 * @param p  the peer
 * @return   the data, or NULL
 */
void *at_peer_data(const at_peer *p) {
    return p->data;
}

/* ---- worker and manager side ---- */

struct at_client {
    at_net            *net;
    uv_timer_t         timer; /* next dial */
    at_conn           *conn;
    char               (*masters)[ADDR_MAX + 1];
    size_t             nmasters, next;
    char               id[AT_ID_MAX + 1];
    uint8_t            role;
    uint64_t           epoch;
    at_client_handlers h;
    void              *ctx;
    at_backoff         backoff;
    at_backoff         first_backoff;          /* after a connection that worked */
    char               redirect[ADDR_MAX + 1]; /* "" = none */
    char               other[ADDR_MAX + 1];    /* where the instance is that we wait for, or "" */
    char               addr[ADDR_MAX + 1];     /* of the master last tried */
    char               api[ADDR_MAX + 1];      /* where managers reach the master we are connected to, or "" */
    int                version;                /* of the language to speak */
    int                older;                  /* try that same master again, in an older one */
    int                state;                  /* what the master's WELCOME said about that */
    int                redirects;
    int                ready, stopped;
    int                dialed; /* there is a connection, or an attempt at one */
    int                gone;   /* the timer has been closed */
    int                standby, waiting;
    int                fatal; /* reject code, reported once the connection has closed */
    char               message[256];
    char               (*configured)[ADDR_MAX + 1]; /* the masters in the options */
    size_t             nconfigured;
    int                unsaved;       /* the instance is not on disk yet */
    int                recover;       /* see at_client_options */
    uint32_t           containers;    /* told in HELLO */
    int                lost;          /* a master said that none leads: HELLO tells our blocks */
    char              *instance_file; /* or NULL */
    char              *leave;         /* how to forget the instance; or NULL */
    at_instance        instance;      /* of the cluster, that we belong to */
    char               refused[512];  /* why the last master was refused, or "" */
    int                suspect;       /* the certificate of the master we are connected to is blocked */
};

/**
 * Returns the connection with the master.
 * @param c  the client
 * @return   the connection, or NULL
 */
const at_conn *at_client_conn(const at_client *c) {
    return c->conn;
}

/**
 * Writes down why a master is refused, unless that was the last thing.
 * @param c    the client
 * @param why  why
 */
static void refuse(at_client *c, const char *why) {
    if (strcmp(why, c->refused) != 0) {
        at_log("refusing the master at %s: %s", c->addr, why);
    }
    snprintf(c->refused, sizeof c->refused, "%s", why);
}

/**
 * Checks whether the certificate of the master that we are connected to is
 * blocked, as far as we know: only workers keep the blocks. Such a master may
 * not lead us, but we still say hello: if the block has been undone since, it
 * can show that. See docs/security.md.
 * @param c  the client
 */
static void check_blocked(at_client *c) {
    const char *id = at_conn_peer_id(c->conn); /* NULL without TLS */
    c->suspect     = id && at_block_refuses(at_net_tls(c->net), at_net_cluster(c->net), &c->instance.blocks, id, at_conn_peer_made(c->conn), (uint64_t)time(NULL));
    if (c->suspect) {
        char why[256];
        snprintf(why, sizeof why, "the certificate of master %s has been blocked", id);
        refuse(c, why);
    }
}

/**
 * Called when connected to a master: says hello.
 * @param conn  the connection
 * @param ctx   the client
 */
static void cli_open(at_conn *conn, void *ctx) {
    at_client *c = ctx;
    if (c->stopped) {
        at_close(conn);
        return;
    }
    c->conn = conn;

    /* Only a master may act as one. */
    const char *role = at_conn_peer_role(conn);
    if (role && strcmp(role, "master") != 0) {
        at_log("no secure connection: the certificate of the other side is not a master's");
        at_close(conn);
        return;
    }

    check_blocked(c);

    /* The master has HANDSHAKE_MS to welcome us. The hello tells what we know
     * of our instance of the cluster. */
    at_set_deadline(conn, HANDSHAKE_MS);
    at_hello m      = { c->role, c->id, c->epoch, c->standby != 0, (uint16_t)c->version, self, c->instance.instance, c->instance.generation, c->instance.from, c->instance.chain, c->instance.nchain, c->containers, (uint8_t)(c->recover != 0), 0, { 0 } };
    m.program.state = AT_STATE_VERSION;
    at_buf   b      = { 0 };
    at_arena arena  = { 0 };

    /* Only a master that has lost its cluster needs our blocks, for a
     * recovery. The hello says that it brings them, also when we keep none. */
    m.with_blocks = (uint8_t)(c->lost != 0);
    if (c->lost && c->instance.blocks.len && at_decode_block_set(&arena, c->instance.blocks.data, c->instance.blocks.len, &m.blocks) != AT_OK) {
        memset(&m.blocks, 0, sizeof m.blocks);
    }
    if (at_encode_hello(&b, &m) != AT_OK || at_send(conn, AT_MSG_HELLO, 0, b.data, b.len) != AT_OK) {
        at_close(conn);
    }
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Sets the masters to try: those that the cluster told us of, and also those
 * in our options, which may be new ones.
 * @param c  the client
 */
static void use_masters(at_client *c) {
    /* The cluster's list first, as far as we may connect to them. */
    size_t n = 0;
    for (uint32_t i = 0; i < c->instance.nmasters; i++) {
        if (!at_addr_allowed(c->net, c->instance.masters[i])) {
            continue;
        }
        strcpy(c->masters[n++], c->instance.masters[i]);
    }

    /* Then those in our options that it does not have. */
    for (size_t i = 0; i < c->nconfigured; i++) {
        size_t k = 0;
        while (k < n && strcmp(c->masters[k], c->configured[i]) != 0) {
            k++;
        }
        if (k == n) {
            strcpy(c->masters[n++], c->configured[i]);
        }
    }
    c->nmasters = n;
    c->next     = 0;
}

/**
 * Takes the cluster's list of masters in place of the one we had, and keeps
 * it on disk with the instance, if that has to be written. Only if we keep an
 * instance: others, such as a master's link to another master, have to stay
 * with the address they were given.
 * @param c     the client
 * @param list  the masters
 * @param n     how many
 */
static void learn_masters(at_client *c, const at_master *list, uint32_t n) {
    if (!c->instance_file) {
        return;
    }
    if (at_instance_set_masters(&c->instance, list, n)) {
        use_masters(c);
        c->unsaved = 1;
    }

    /* What is not on disk yet is written now; if that fails, again with the
     * next list. */
    if (c->unsaved) {
        c->unsaved = !at_instance_save(&c->instance, c->instance_file);
        if (c->unsaved) {
            at_log("cannot write %s", c->instance_file);
        }
    }
}

/**
 * Decides whether the master that welcomed us leads our instance of the
 * cluster, or one that follows it; then we join that one, and keep it on disk
 * before we go on. Logs why not, once.
 * @param c  the client
 * @param w  the master's WELCOME
 * @return   nonzero if it may lead us
 */
static int accept_instance(at_client *c, const at_welcome *w) {
    char why[256] = "";
    int  answer   = c->instance_file ? at_instance_check(at_net_tls(c->net), at_net_cluster(c->net), &c->instance, w, why, sizeof why) : AT_INSTANCE_SAME;
    if (answer == AT_INSTANCE_REFUSED) {
        char full[512];
        snprintf(full, sizeof full, "%s. To move this one to another cluster: %s", why, c->leave ? c->leave : "--leave");
        refuse(c, full);
        return 0;
    }
    c->refused[0] = 0;

    /* Only now may it tell us anything, also where the masters are. */
    if (answer == AT_INSTANCE_NEW) {
        at_instance_take(&c->instance, w);
        c->unsaved = 1;
    }
    learn_masters(c, w->masters, w->nmasters);
    return !c->unsaved;
}

/**
 * Gives a master of an instance that follows ours the blocks that we keep: it
 * may not have had them all when it was recovered. See docs/recovery.md.
 * @param c  the client
 */
static void bring_blocks(at_client *c) {
    if (c->role == AT_ROLE_WORKER && c->instance.from && c->instance.blocks.len) {
        at_send(c->conn, AT_MSG_BLOCK_SET, 0, c->instance.blocks.data, c->instance.blocks.len);
    }
}

/**
 * Handles REJECT: what to do next.
 * @param c  the client
 * @param m  why the master refused
 */
static void handle_reject(at_client *c, const at_reject *m) {
    /* Standing by, we wait for the other instance to go, and then take over
     * with a new epoch. */
    if (c->standby && (m->code == AT_REJECT_BUSY || m->code == AT_REJECT_FENCED)) {
        c->epoch = 0;
        if (!c->waiting) {
            at_log("standing by: another instance is connected");
        }
        c->waiting = 1;
        snprintf(c->other, sizeof c->other, "%s", m->code == AT_REJECT_BUSY ? m->leader : "");
        return;
    }

    /* The same master is tried again in an older version of the protocol;
     * any other refusal is final. */
    if (m->code == AT_REJECT_VERSION && c->version > AT_PROTOCOL_OLDEST) {
        c->older = 1;
        return;
    }
    if (m->code != AT_REJECT_NOT_LEADER) {
        c->fatal = m->code;
        strncpy(c->message, m->message, sizeof c->message - 1);
        return;
    }

    /* Not the leader: we go to the one it names; if it names none, no
     * master leads. */
    if (strlen(m->leader) <= ADDR_MAX && at_addr_valid(m->leader)) {
        strcpy(c->redirect, m->leader);
        return;
    }
    c->lost = 1;
}

/**
 * Starts the session that a master's WELCOME grants.
 * @param c  the client
 * @param m  the WELCOME
 */
static void start_session(at_client *c, const at_welcome *m) {
    c->epoch     = m->epoch;
    c->state     = m->state;
    c->ready     = 1;
    c->redirects = 0;
    c->waiting   = 0;
    c->lost      = 0;
    c->backoff   = c->first_backoff;

    /* The handshake is over. */
    at_set_deadline(c->conn, 0);
    bring_blocks(c);
    c->h.on_ready(c, c->ctx);
}

/**
 * Finds a master in a list of masters by its ID.
 * @param list  the masters
 * @param n     how many
 * @param id    the ID
 * @return      where managers reach it, or NULL if it is not there or has no such address
 */
static const char *api_of(const at_master *list, uint32_t n, const char *id) {
    for (uint32_t i = 0; i < n; i++) {
        if (!list[i].id || strcmp(list[i].id, id) != 0) {
            continue;
        }
        return list[i].api && *list[i].api ? list[i].api : NULL;
    }
    return NULL;
}

/**
 * Notes where managers reach the master that we are connected to, and says
 * so if that is new, or if asked. That master is found in the list that it
 * sent by the ID in its certificate, not by the address that we dialed, which
 * may be another name for it. If it is not there, nothing is said: the next
 * list may have it.
 * @param c       the client
 * @param list    the masters
 * @param n       how many
 * @param always  say it even if it is the same
 */
static void note_api(at_client *c, const at_master *list, uint32_t n, int always) {
    const char *id  = c->h.on_master && c->conn ? at_conn_peer_id(c->conn) : NULL; /* NULL without TLS */
    const char *api = id ? api_of(list, n, id) : NULL;
    if (id && !api) {
        at_log("master %s is not in the list of masters that it sent, or has no API address there", id);
    }
    if (!api || (!always && strcmp(api, c->api) == 0)) {
        return;
    }

    snprintf(c->api, sizeof c->api, "%s", api);
    if (c->h.on_master) {
        c->h.on_master(c, c->api, c->ctx);
    }
}

/**
 * Handles WELCOME.
 * @param c  the client
 * @param f  the frame
 * @return   nonzero to stay connected
 */
static int handle_welcome(at_client *c, const at_frame *f) {
    at_arena   arena = { 0 };
    at_welcome m;
    int        ok = at_decode_welcome(&arena, f->data, f->len, &m) == AT_OK && accept_instance(c, &m);
    if (ok) {
        note_api(c, m.masters, m.nmasters, 1);
        start_session(c, &m);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Handles a new list of masters.
 * @param c  the client
 * @param f  the frame
 * @return   nonzero to stay connected
 */
static int handle_new_list(at_client *c, const at_frame *f) {
    at_arena       arena = { 0 };
    at_master_list m;
    int            ok = at_decode_master_list(&arena, f->data, f->len, &m) == AT_OK;
    if (ok) {
        learn_masters(c, m.masters, m.nmasters);
        note_api(c, m.masters, m.nmasters, 0);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Handles WELCOME, a new list of masters, and REJECT.
 * @param c  the client
 * @param f  the frame
 * @return   nonzero to stay connected
 */
static int handle_session_frame(at_client *c, const at_frame *f) {
    if (f->type == AT_MSG_WELCOME && !c->ready) {
        return handle_welcome(c, f);
    }
    if (f->type == AT_MSG_NEW_LIST && c->ready) {
        return handle_new_list(c, f);
    }
    if (f->type != AT_MSG_REJECT) {
        return 0;
    }

    /* After a REJECT the connection ends. */
    at_arena  arena = { 0 };
    at_reject m;
    if (at_decode_reject(&arena, f->data, f->len, &m) == AT_OK) {
        handle_reject(c, &m);
    }
    at_arena_free(&arena);
    return 0;
}

/**
 * Handles a frame from a master whose certificate is blocked. The only thing
 * taken from it is the proof that an admin has undone the block, which is in
 * the blocks that a leader sends after WELCOME; then we connect to it again.
 * @param c  the client
 * @param f  the frame
 * @return   nonzero to stay connected
 */
static int handle_suspect(at_client *c, const at_frame *f) {
    if (f->type != AT_MSG_BLOCK_SET) {
        return f->type == AT_MSG_WELCOME;
    }

    at_buf      brought = { (uint8_t *)(uintptr_t)f->data, f->len, f->len }, keep = { 0 };
    const char *id = at_conn_peer_id(c->conn);
    if (at_block_lift(at_net_tls(c->net), at_net_cluster(c->net), &c->instance.blocks, &brought, id, at_conn_peer_made(c->conn), (uint64_t)time(NULL), &keep)) {
        at_log("the certificate of master %s is not blocked any more", id);
        at_client_set_blocks(c, keep.data, keep.len);
        strcpy(c->redirect, c->addr);
    }
    at_buf_free(&keep);
    return 0;
}

/**
 * Handles a frame from the master.
 * @param conn  the connection
 * @param f     the frame
 * @param ctx   the client
 */
static void cli_frame(at_conn *conn, const at_frame *f, void *ctx) {
    at_client *c = ctx;
    if (c->suspect) {
        if (!handle_suspect(c, f)) {
            at_close(conn);
        }
        return;
    }

    if (f->type >= AT_MSG_APP_FIRST && c->ready) {
        c->h.on_message(c, f, c->ctx);
    } else if (!handle_session_frame(c, f)) {
        at_close(conn);
    }
}

static void on_dial_timer(uv_timer_t *timer);

/**
 * Plans the next attempt to connect: at once if redirected, or if the master
 * did not know the language; otherwise after a random delay.
 * @param c  the client
 */
static void dial_later(at_client *c) {
    uint32_t delay = 0;
    if (c->older) {
        c->older = 0;
        c->version--;
        strcpy(c->redirect, c->addr);
        uv_timer_start(&c->timer, on_dial_timer, 0, 0);
        return;
    }

    /* Each connection starts in the newest: another master may know it. */
    c->version = AT_PROTOCOL_VERSION;
    if (!c->redirect[0] || c->redirects++ >= MAX_REDIRECTS) {
        uint32_t r = 0;
        uv_random(NULL, NULL, &r, sizeof r, 0, NULL);
        c->redirect[0] = 0;
        c->redirects   = 0; /* after the wait, there may be another leader to follow to */
        delay          = at_backoff_next(&c->backoff, r);
    }
    uv_timer_start(&c->timer, on_dial_timer, delay, 0);
}

/**
 * Called when the connection to the master has closed, or could not be made.
 * @param conn    the connection
 * @param reason  why, an at_close_reason
 * @param ctx     the client
 */
static void cli_close(at_conn *conn, int reason, void *ctx) {
    (void)conn;
    at_client *c         = ctx;
    int        was_ready = c->ready;
    c->conn              = NULL;
    c->dialed            = 0;
    c->ready             = 0;
    if (c->stopped) {
        return;
    }

    /* on_down may stop the client. */
    if (was_ready) {
        c->h.on_down(c, reason, c->ctx);
    }
    if (c->stopped) {
        return;
    }

    /* A final refusal stops it; anything but a shutdown is tried again. */
    if (c->fatal) {
        at_client_stop(c);
        c->h.on_fatal(c, c->fatal, c->message, c->ctx);
    } else if (reason != AT_CLOSE_SHUTDOWN) {
        dial_later(c);
    }
}

/**
 * Tries to connect to the next master.
 * @param timer  the client's timer
 */
static void on_dial_timer(uv_timer_t *timer) {
    static const at_handlers handlers = { cli_open, cli_frame, cli_close };
    at_client               *c        = timer->data;
    strcpy(c->addr, c->redirect[0] ? c->redirect : c->masters[c->next++ % c->nmasters]);
    c->redirect[0] = 0;
    c->dialed      = at_dial(c->net, c->addr, &handlers, c) == AT_OK;
    if (!c->dialed) {
        dial_later(c);
    }
}

/**
 * Reads the instance of the cluster that we belong to, if we keep one. Exits
 * if the file is not valid: without it, we cannot tell which master may lead
 * us.
 * @param c     the client
 * @param path  the file, or NULL
 */
static void load_instance(at_client *c, const char *path) {
    char why[512];
    if (!path) {
        return;
    }
    c->instance_file = strcpy(at_xcalloc(1, strlen(path) + 1), path);
    if (!at_instance_load(&c->instance, path, why, sizeof why)) {
        at_die("%s", why);
    }
}

/**
 * Checks the options of a client.
 * @param net  the network
 * @param o    the options
 * @return     nonzero if they are valid
 */
static int options_valid(const at_net *net, const at_client_options *o) {
    if (!o->nmasters || !at_id_valid(o->id)) {
        return 0;
    }
    if (o->role < AT_ROLE_WORKER || o->role > AT_ROLE_MASTER) {
        return 0;
    }
    for (size_t i = 0; i < o->nmasters; i++) {
        if (strlen(o->masters[i]) > ADDR_MAX || !at_addr_allowed(net, o->masters[i])) {
            return 0;
        }
    }
    return 1;
}

/**
 * Connects to a master, and keeps reconnecting.
 * @param net  the network
 * @param o    the options, which are copied
 * @param h    the callbacks, which are copied
 * @param ctx  passed to them
 * @return     the client, or NULL if an option is invalid
 */
at_client *at_client_start(at_net *net, const at_client_options *o,
                           const at_client_handlers *h, void *ctx) {
    if (!options_valid(net, o)) {
        return NULL;
    }
    at_client *c = calloc(1, sizeof *c);
    if (!c) {
        return NULL;
    }

    /* There is room for the masters in the options and the cluster's. */
    c->masters    = at_xcalloc(o->nmasters + AT_MAX_MASTERS, sizeof *c->masters);
    c->configured = at_xcalloc(o->nmasters, sizeof *c->configured);
    for (size_t i = 0; i < o->nmasters; i++) {
        strcpy(c->configured[i], o->masters[i]);
    }
    c->nconfigured = o->nmasters;

    strcpy(c->id, o->id);
    c->role    = o->role;
    c->epoch   = o->epoch;
    c->standby = o->standby;
    c->recover = o->recover;
    c->version = AT_PROTOCOL_VERSION;

    c->net = net;
    c->h   = *h;
    c->ctx = ctx;

    /* After a connection that worked, the delays start again from the first. */
    c->backoff = (at_backoff)AT_BACKOFF_INIT;
    if (o->max_backoff_ms) {
        c->backoff.max_ms = o->max_backoff_ms;
    }
    c->first_backoff = c->backoff;

    /* The masters to try come from the instance we keep, and the options. */
    load_instance(c, o->instance_file);
    if (!o->instance_file) {
        c->instance.instance = o->instance;
    }
    c->leave = o->leave ? strcpy(at_xcalloc(1, strlen(o->leave) + 1), o->leave) : NULL;
    use_masters(c);

    /* The first attempt is at once. */
    uv_timer_init(at_net_loop(net), &c->timer);
    c->timer.data = c;
    uv_timer_start(&c->timer, on_dial_timer, 0, 0);
    return c;
}

/**
 * Called when the timer of a stopped client has been closed.
 * @param timer  the timer
 */
static void on_client_closed(uv_handle_t *timer) {
    at_client *c = timer->data;
    c->gone      = 1;
}

/**
 * Disconnects. No callbacks follow. Call it before at_net_destroy.
 * @param c  the client
 */
void at_client_stop(at_client *c) {
    if (c->stopped) {
        return;
    }
    c->stopped = 1;
    uv_close((uv_handle_t *)&c->timer, on_client_closed);
    if (c->conn) {
        at_close(c->conn);
    }
}

/**
 * Checks whether a stopped client can be freed before at_net_destroy. Not in
 * one of its own callbacks.
 * @param c  the client
 * @return   nonzero if so
 */
int at_client_gone(const at_client *c) {
    return c->gone && !c->dialed;
}

/**
 * Frees a client. Call it after at_net_destroy, or once at_client_gone.
 * @param c  the client, or NULL
 */
void at_client_free(at_client *c) {
    if (!c) {
        return;
    }
    free(c->masters);
    free(c->configured);
    free(c->instance_file);
    free(c->leave);
    at_instance_free(&c->instance);
    free(c);
}

/**
 * Sends a message to the master.
 * @param c           the client
 * @param type        the message type
 * @param request_id  the request ID
 * @param payload     the encoded message
 * @return            AT_OK or an error
 */
int at_client_send(at_client *c, uint16_t type, uint64_t request_id, const at_buf *payload) {
    if (!c->ready || c->stopped) {
        return AT_ERR_NOT_OPEN;
    }
    if (type < AT_MSG_APP_FIRST) {
        return AT_ERR_INVALID;
    }
    return at_send(c->conn, type, request_id, payload->data, payload->len);
}

/**
 * Sets how many Atlas containers we have, which the next HELLO tells. A
 * master that has lost its cluster shows that to people.
 * @param c  the client
 * @param n  how many
 */
void at_client_set_containers(at_client *c, uint32_t n) {
    c->containers = n;
}

/**
 * Keeps the blocks that a master sent, on disk too.
 * @param c     the client
 * @param data  an encoded at_block_set
 * @param len   its length
 */
void at_client_set_blocks(at_client *c, const uint8_t *data, size_t len) {
    if (c->instance_file && at_instance_set_blocks(&c->instance, data, len) && !at_instance_save(&c->instance, c->instance_file)) {
        at_log("cannot write %s", c->instance_file);
    }
}

/**
 * Forgets the instance that we came from: the master has taken over our tasks.
 * Keeps that on disk.
 * @param c  the client
 */
void at_client_joined(at_client *c) {
    if (!c->instance_file || !c->instance.from) {
        return;
    }
    c->instance.from = 0;
    if (!at_instance_save(&c->instance, c->instance_file)) {
        at_log("cannot write %s", c->instance_file);
    }
}

/**
 * Tells the epoch the master granted us.
 * @param c  the client
 * @return   the epoch, or 0 before the first connect
 */
uint64_t at_client_epoch(const at_client *c) {
    return c->epoch;
}

/**
 * Tells which language is spoken with the master.
 * @param c  the client, which must be connected
 * @return   its version
 */
int at_client_version(const at_client *c) {
    return c->version;
}

/**
 * Tells what the master knows of what masters save.
 * @param c  the client, which must be connected
 * @return   the newest version of that
 */
int at_client_state(const at_client *c) {
    return c->state;
}

/**
 * Tells whether we are standing by for another instance.
 * @param c  the client
 * @return   nonzero if so
 */
int at_client_waiting(const at_client *c) {
    return c->waiting;
}

/**
 * Tells where the instance is that we are waiting for.
 * @param c  the client
 * @return   its address, without a port; or "" if that is not known
 */
const char *at_client_other(const at_client *c) {
    return c->other;
}
