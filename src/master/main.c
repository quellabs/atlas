/* atlas master: keeps the cluster state and decides on claims.
 *
 * Nothing changes the state directly. A change is proposed to the masters; once
 * most of them have it, on_commit applies it and tells the peers concerned. The
 * masters that do not lead run the same code with nobody connected. */
#include "atlas/session.h"
#include "core/cluster.h"
#include "cli/config.h"
#include "cli/programs.h"
#include "core/util.h"
#include "master/census.h"
#include "master/logins.h"
#include "master/replica.h"
#include "net/block.h"
#include "net/proof.h"
#include "net/instance.h"
#include "net/seal.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/rollout.h"
#include "upgrade/updater.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

/* How long after an upgrade the masters start saving things that the program
 * from before cannot read. Until then that one can be put back. */
#ifndef GO_BACK_MS
#define GO_BACK_MS (10 * 60 * 1000)
#endif

/* Their numbers are saved, so they never change. */
enum record {
    R_ADMIT = 2,       /* id; num = requested epoch; data = role, nonce */
    R_NODE_UP,         /* id; data = node_report */
    R_NODE_DOWN,       /* id */
    R_NODE_LOST,       /* id */
    R_TASK_STATUS,     /* id = node; data = task_status */
    R_CLAIM,           /* id = owner; num = epoch; data = claim */
    R_TASK_STOP,       /* num = epoch, or 0 if not fenced: an admin; data = task_ref */
    R_TASK_SEEN,       /* num = epoch; data = task_ref */
    R_DOCUMENT,        /* id = name; num = nonce; data = the document */
    R_SECRET,          /* as R_DOCUMENT */
    R_VERSION,         /* num = the AT_STATE_VERSION of the records after it */
    R_REMOVE,          /* id = a manager; num = nonce */
    R_BLOCK,           /* num = nonce; data = an at_block_set of the block, with the admin's certificate */
    R_ADOPT,           /* id = node; data = an at_adopt, of a task that it has */
    R_NODE_REMOVE,     /* id; num = nonce */
    R_RECOVERY,        /* num = the AT_STATE_VERSION from here on; data = an at_recovered: see docs/recovery.md */
    R_RECOVERED,       /* num = nonce: claims may be made again */
    R_NODE_UNVERIFIED, /* id; data = node_report: it cannot show where its containers come from */
    R_TRUST,           /* id = an unverified node; num = nonce; data = the admin who trusts it */
    R_SAVED = 100      /* this and higher: a part of a snapshot, plus its at_saved_kind */
};

/* A connected peer. */
typedef struct link {
    struct link *next;
    at_peer     *peer;
    int          role;
    uint64_t     nonce;      /* matches a pending peer to its R_ADMIT */
    int          reported;   /* worker: sent its node report */
    int          asked;      /* worker: is to send its tasks, and then that report again */
    int          unverified; /* worker: cannot show where some of its containers come from */
    int          trusted;    /* worker: an admin trusts it; its tasks are taken over without proof */
    at_buf      *records;    /* worker, once asked: the tasks that it sent, each an at_task_proof */
    size_t       nrecords;
    at_buf       report; /* worker, while unverified: its last report */
    int          watching;
    int          blocked;                /* it is being disconnected: its certificate does not count any more */
    char         logs_of[AT_ID_MAX + 1]; /* the node it waits for, for the output of a task; or "" */
    uint64_t     change, request;        /* admin: the change of masters it waits for, and what it called that */
    at_buf       login;                  /* admin: the login that it wants stored, an at_login; or empty */
    uint64_t     login_request;
    char         login_node[AT_ID_MAX + 1]; /* the node that checks it, or "" */
} link;

static at_net     *net;
static at_replica *replica;
static at_server  *server; /* where workers, managers and people connect */
static at_cluster *cluster;
static link       *links;
static uint64_t    last_nonce;
static uint64_t    blocking; /* the nonce of who blocks a certificate, until that is committed */
static uint64_t    lost_ms = 60000;
static at_heard    heard;      /* workers, while no master leads: see docs/recovery.md */
static uint64_t    recovering; /* the nonce of who recovers the cluster, until that is committed */
static int         stopping;

static const char        *listen_addr = "127.0.0.1:7400", *tls_dir;
static const char        *masters[2 * AT_MAX_MASTERS]; /* where to ask to join, without a journal */
static size_t             nmasters;
static at_replica_options options = { .id = "m1", .path = "atlas.journal", .compact_size = 4u << 20 };
static const char        *instance_file; /* in our folder, if we have one: see docs/setup.md */
static at_instance        kept;          /* what is in it */

/* ---- finding and telling peers ---- */

/**
 * Checks whether a peer has been accepted.
 *
 * @param l  the peer's link
 * @return   nonzero if it has
 */
static int is_accepted(const link *l) {
    return at_peer_epoch(l->peer) != 0 && !l->blocked;
}

/**
 * Checks whether the certificate at the other end of a connection has been
 * blocked.
 *
 * @param c    the connection, or NULL
 * @param ctx  not used
 * @return     nonzero if it has
 */
static int is_blocked(const at_conn *c, void *ctx) {
    (void)ctx;
    const char *id = c ? at_conn_peer_id(c) : NULL;
    return id && at_cluster_is_blocked(cluster, id, at_conn_peer_made(c));
}

/**
 * Disconnects a peer whose certificate has been blocked.
 *
 * @param l  its link
 */
static void refuse_blocked(link *l) {
    at_log("refused %s: its certificate has been blocked", at_conn_peer_id(at_peer_conn(l->peer)));
    l->blocked = 1;
    at_peer_reject(l->peer, AT_REJECT_DENIED, NULL, "this certificate has been blocked");
}

/**
 * Disconnects everyone whose certificate has been blocked.
 *
 * @return  how many had connected to us
 */
static size_t disconnect_blocked(void) {
    size_t n = 0;
    for (link *l = links; l; l = l->next) {
        if (!l->blocked && is_blocked(at_peer_conn(l->peer), NULL)) {
            refuse_blocked(l);
            n++;
        }
    }
    if (replica) {
        at_replica_check_links(replica);
    }
    return n;
}

/**
 * Finds a connected peer.
 *
 * @param role  its role
 * @param id    its ID
 * @return      its link, or NULL
 */
static link *find_peer(int role, const char *id) {
    for (link *l = links; l; l = l->next) {
        if (l->role == role && is_accepted(l) && strcmp(at_peer_id(l->peer), id) == 0) {
            return l;
        }
    }
    return NULL;
}

/**
 * Finds the connected worker of a node.
 *
 * @param node  the node's ID
 * @return      its link, or NULL
 */
static link *find_worker(const char *node) {
    return find_peer(AT_ROLE_WORKER, node);
}

/**
 * Tells a task's worker to start it, if the worker is connected, with the
 * proof that we gave it to that node: see docs/recovery.md. We sign it when
 * we send it, as a signature differs each time, and every master must apply
 * the claim alike.
 *
 * @param t  the task
 */
static void send_start(const at_cluster_task *t) {
    static uint8_t signature[AT_MAX_SIGNATURE];
    link          *l = find_worker(t->node->id);
    at_buf         b = { 0 }, own = { 0 };
    at_task_proof  m = {
        t->spec, at_replica_members(replica)->cluster, { NULL, 0 },
          NULL, 0
    };
    if (!l) {
        return;
    }

    if (tls_dir && at_cert_read(tls_dir, &own)) {
        at_cert cert = { own.data, (uint32_t)own.len };
        if (!at_proof_sign(&m, at_net_cluster(net), t->node->id, &cert, tls_dir, signature)) {
            at_log("warning: cannot sign task %s/%s with our key: after a recovery it cannot be taken over", t->spec.owner, t->spec.task.id);
        }
    }
    if (at_encode_task_proof(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_TASK_START, 0, &b);
    }
    at_buf_free(&b);
    at_buf_free(&own);
}

/**
 * Encodes the blocks that workers keep.
 *
 * @param b  set to them
 * @return   nonzero on success
 */
static int encode_block_set(at_buf *b) {
    at_arena     arena = { 0 };
    at_block_set s;
    at_cluster_block_set(cluster, &arena, &s);
    int ok = at_encode_block_set(b, &s) == AT_OK;
    free(s.blocks);
    free(s.certs);
    at_arena_free(&arena);
    return ok;
}

/**
 * Gives workers the blocks to keep, in case all masters are lost: one that was
 * just accepted, or all of them once a block is added.
 *
 * @param only  the worker's link, or NULL for all
 */
static void send_block_set(const link *only) {
    at_buf b = { 0 };
    if (!encode_block_set(&b)) {
        return;
    }
    for (const link *l = links; l; l = l->next) {
        if ((only ? l == only : l->role == AT_ROLE_WORKER && is_accepted(l)) && l->role == AT_ROLE_WORKER) {
            at_peer_send(l->peer, AT_MSG_BLOCK_SET, 0, &b);
        }
    }
    at_buf_free(&b);
}

/**
 * Sends a worker a message about a task, if the worker is connected.
 *
 * @param node  the node's ID
 * @param type  the message type
 * @param ref   the task
 */
static void send_ref(const char *node, uint16_t type, const at_task_ref *ref) {
    link  *l = find_worker(node);
    at_buf b = { 0 };
    if (l && at_encode_task_ref(&b, ref) == AT_OK) {
        at_peer_send(l->peer, type, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells a task's worker to stop it, if the worker is connected.
 *
 * @param t  the task
 */
static void send_stop(const at_cluster_task *t) {
    at_task_ref ref = { t->spec.owner, t->spec.task.id };
    send_ref(t->node->id, AT_MSG_TASK_STOP, &ref);
}

/**
 * Encodes a node for watchers.
 *
 * @param b  the buffer
 * @param n  the node
 * @return   nonzero on success
 */
static int encode_node(at_buf *b, const at_node *n) {
    at_taken_port *ports;
    size_t         count = at_cluster_taken_ports(cluster, n, &ports);
    at_node_info   m     = { 0 };
    m.revision           = cluster->revision;
    m.id                 = n->id;
    m.status             = n->status;
    m.os                 = n->os;
    m.arch               = n->arch;
    m.total              = n->total;
    m.used               = (at_resources){ (uint32_t)n->used_cpu, n->used_memory };
    m.volumes            = n->volumes;
    m.nvolumes           = n->nvolumes;
    m.address            = n->address;
    m.ports              = ports;
    m.nports             = (uint32_t)(count < AT_MAX_TAKEN ? count : AT_MAX_TAKEN);

    int ok = at_encode_node_info(b, &m) == AT_OK;
    free(ports);
    return ok;
}

/**
 * Encodes a task for watchers.
 *
 * @param b  the buffer
 * @param t  the task
 * @return   nonzero on success
 */
static int encode_task(at_buf *b, const at_cluster_task *t) {
    at_task_info m = {
        cluster->revision,
        { { t->spec.owner, t->spec.task.id }, t->state, t->exit_code, t->message, t->health },
        t->spec.task.group,
        t->node->id,
        t->spec.task.image,
        t->spec.task.resources,
        t->stop != 0,
        t->spec.task.ports,
        t->spec.task.nports,
        (uint8_t)at_cluster_doubtful(cluster, t),
        (uint8_t)t->taken_over
    };
    return at_encode_task_info(b, &m) == AT_OK;
}

/**
 * Encodes whether the cluster is being recovered, for watchers.
 *
 * @param b  the buffer
 * @return   nonzero if there is something to tell: the cluster was recovered
 */
static int encode_recovery(at_buf *b) {
    at_recovery_state m = { cluster->chain.n, (uint8_t)(cluster->recovering != 0) };
    return cluster->chain.n && at_encode_recovery_state(b, &m) == AT_OK;
}

/**
 * Sends a message to everyone who is watching.
 *
 * @param type  the message type
 * @param b     the message
 */
static void tell_watchers(uint16_t type, const at_buf *b) {
    for (link *l = links; l; l = l->next) {
        if (l->watching) {
            at_peer_send(l->peer, type, 0, b);
        }
    }
}

/**
 * Tells watchers whether the cluster is being recovered.
 */
static void tell_recovery(void) {
    at_buf b = { 0 };
    if (encode_recovery(&b)) {
        tell_watchers(AT_MSG_RECOVERY, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers about a node that has changed.
 *
 * @param n    the node
 * @param ctx  not used
 */
static void on_node_changed(const at_node *n, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_node(&b, n)) {
        tell_watchers(AT_MSG_NODE, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers about a task that has changed.
 *
 * @param t    the task
 * @param ctx  not used
 */
static void on_task_changed(const at_cluster_task *t, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_task(&b, t)) {
        tell_watchers(AT_MSG_TASK, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a new watcher everything there is.
 *
 * @param p  the peer
 */
static void send_snapshot(at_peer *p) {
    at_buf b = { 0 };
    for (size_t i = 0; i < cluster->nnodes; i++) {
        if (encode_node(&b, cluster->nodes[i])) {
            at_peer_send(p, AT_MSG_NODE, 0, &b);
        }
    }
    for (size_t i = 0; i < cluster->ntasks; i++) {
        if (encode_task(&b, cluster->tasks[i])) {
            at_peer_send(p, AT_MSG_TASK, 0, &b);
        }
    }
    if (encode_recovery(&b)) {
        at_peer_send(p, AT_MSG_RECOVERY, 0, &b);
    }
    at_synced m = { cluster->revision };
    if (at_encode_synced(&b, &m) == AT_OK) {
        at_peer_send(p, AT_MSG_SYNCED, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a peer a document.
 *
 * @param p           the peer
 * @param type        the message type
 * @param request_id  the request ID
 * @param name        the document's name
 * @param d           the document; NULL is sent as an empty one
 */
static void send_document(at_peer *p, uint16_t type, uint64_t request_id, const char *name, const at_stored_document *d) {
    at_document m = { name, d ? d->data : NULL, d ? (uint32_t)d->len : 0 };
    at_buf      b = { 0 };
    if (at_encode_document(&b, &m) == AT_OK) {
        at_peer_send(p, type, request_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a manager its document, if there is one.
 *
 * @param l  the manager's link
 */
static void send_own_document(const link *l) {
    const at_stored_document *d = at_cluster_document(cluster, at_peer_id(l->peer));
    if (d) {
        send_document(l->peer, AT_MSG_DOCUMENT, 0, d->name, d);
    }
}

/**
 * Sends a manager its secret, if there is one.
 *
 * @param l  the manager's link
 */
static void send_secret(const link *l) {
    const at_stored_document *d = at_cluster_secret(cluster, at_peer_id(l->peer));
    if (d) {
        send_document(l->peer, AT_MSG_SECRET, 0, d->name, d);
    }
}

/**
 * Finds a manager that wants to know of changes.
 *
 * @param id  its ID
 * @return    its link, or NULL
 */
static const link *find_watcher(const char *id) {
    const link *l = find_peer(AT_ROLE_MANAGER, id);
    return l && l->watching ? l : NULL;
}

/* ---- logins for registries ---- */

/**
 * Gives the key of the logins to another master. This happens before it gets
 * the logins themselves, so a master that has those can read them.
 *
 * @param l  the master's link
 */
static void send_key(const link *l) {
    at_buf b = { 0 };
    if (at_logins_key() && l->role == AT_ROLE_MASTER && is_accepted(l)) {
        at_buf_add(&b, at_logins_key(), AT_SEAL_KEY);
        at_peer_send(l->peer, AT_MSG_KEY, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Gives the key of the logins to all other masters.
 */
static void send_keys(void) {
    for (const link *l = links; l; l = l->next) {
        send_key(l);
    }
}

/**
 * Answers an admin who wants a login stored.
 *
 * @param l        the admin's link
 * @param ok       whether it is stored
 * @param message  what to tell them, or ""
 */
static void answer_login(link *l, int ok, const char *message) {
    at_master_result m = { (uint8_t)ok, message };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOGIN_SET, l->login_request, &b);
    }
    at_buf_free(&b);
    at_buf_free(&l->login);
    l->login_node[0] = '\0';
}

/**
 * Tells an admin that their login has been stored.
 *
 * @param l  the admin's link
 */
static void login_stored(link *l) {
    char     message[AT_REGISTRY_MAX + 128] = "";
    at_arena arena                          = { 0 };
    at_login m;
    if (at_decode_login(&arena, l->login.data, l->login.len, &m) == AT_OK) {
        const char *what = *m.username ? "Logged in to" : "Logged out of";
        const char *but  = *m.username && !l->login_node[0] ? " No machine was there to check the password." : "";
        snprintf(message, sizeof message, "%s %s.%s", what, m.registry, but);
    }
    at_arena_free(&arena);
    answer_login(l, 1, message);
}

/* ---- applying committed records ---- */

/**
 * Answers a worker that told us about a task, with what we want done with it.
 *
 * @param node  the node's ID
 * @param s     what the worker said
 */
static void answer_status(const char *node, const at_task_status *s) {
    const at_cluster_task *t = at_cluster_find_task(cluster, s->task.owner, s->task.id);
    if (!t && at_task_final(s->state)) {
        send_ref(node, AT_MSG_TASK_FORGET, &s->task); /* as we did */
    } else if (!t && at_replica_leading(replica)) {
        /* Perhaps this master has an old journal. Killing what we don't know
         * would then kill what was started since. */
        at_log("warning: node %s has unknown task %s/%s; leaving it alone", node, s->task.owner, s->task.id);
    } else if (t && (strcmp(t->node->id, node) != 0 || at_task_final(t->state))) {
        send_ref(node, at_task_final(s->state) ? AT_MSG_TASK_FORGET : AT_MSG_TASK_STOP, &s->task);
    }
}

/**
 * Applies R_ADMIT: lets a peer in, or refuses it.
 *
 * @param r  the record
 */
static void apply_admit(const at_record *r) {
    if (r->len != 9) {
        return;
    }
    uint64_t nonce, granted = 0;
    memcpy(&nonce, r->data + 1, sizeof nonce);
    int result = at_fence_admit(cluster->fence, r->data[0], r->id, r->num, &granted);
    for (link *l = links; l; l = l->next) {
        if (l->nonce != nonce || is_accepted(l)) {
            continue;
        }
        if (result == AT_ERR_FENCED) {
            at_log("refused %s: a newer instance has taken over", r->id);
            at_peer_reject(l->peer, AT_REJECT_FENCED, NULL, "a newer instance has taken over");
        } else if (result != AT_OK) {
            at_peer_reject(l->peer, AT_REJECT_DENIED, NULL, "cannot be admitted");
        } else if (at_peer_accept(l->peer, granted) == AT_OK) {
            at_log("%s %s connected, epoch %llu", l->role == AT_ROLE_WORKER ? "worker" : "manager", r->id,
                   (unsigned long long)granted);
            send_block_set(l);
        }
        return;
    }
}

/**
 * Checks whether an instance is one that the cluster's instance follows from.
 *
 * @param instance  the instance, or 0
 * @return          nonzero if it is
 */
static int is_before(uint64_t instance) {
    for (uint32_t i = 0; instance && i < cluster->chain.n; i++) {
        if (cluster->chain.statements[i].previous == instance) {
            return 1;
        }
    }
    return 0;
}

/**
 * Tells a worker that came from an instance before ours that its node has
 * joined, so that it forgets that instance.
 *
 * @param node  its node
 */
static void send_joined(const char *node) {
    link  *l    = find_worker(node);
    at_buf none = { 0 };
    if (l) {
        const at_instance *in = at_peer_instance(l->peer);
        if (is_before(in->instance) || in->from) {
            at_peer_send(l->peer, AT_MSG_JOINED, 0, &none);
        }
    }
}

/**
 * Applies R_NODE_UP: a worker has connected and reported.
 *
 * @param r  the record
 */
static void apply_node_up(const at_record *r) {
    at_arena       arena = { 0 };
    at_node_report report;
    if (at_decode_node_report(&arena, r->data, r->len, &report) == AT_OK) {
        at_cluster_node_up(cluster, r->id, &report);
        send_joined(r->id);
        for (uint32_t i = 0; i < report.ntasks; i++) {
            answer_status(r->id, &report.tasks[i]);
        }
        for (size_t i = 0; i < cluster->ntasks; i++) {
            const at_cluster_task *t = cluster->tasks[i];
            if (strcmp(t->node->id, r->id) != 0 || at_task_final(t->state)) {
                continue;
            }
            /* Harmless if the worker already has it. */
            if (t->state != AT_TASK_RUNNING) {
                send_start(t);
            }
            if (t->stop) {
                send_stop(t);
            }
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_ADOPT: a worker has a task, and we have lost all that we knew.
 *
 * @param r  the record
 */
static void apply_adopt(const at_record *r) {
    at_arena arena = { 0 };
    at_adopt m;
    if (at_decode_adopt(&arena, r->data, r->len, &m) == AT_OK) {
        at_cluster_adopt(cluster, r->id, &m);

        at_node *n = at_cluster_node(cluster, r->id);
        if (n && n->status == AT_NODE_DOWN) {
            n->down_since = uv_now(at_net_loop(net));
        }
    }
    at_arena_free(&arena);
}

static void send_outcome(const link *l, uint16_t type, uint64_t request, int ok, const char *message);

/**
 * Applies R_NODE_UNVERIFIED: a worker cannot show where its containers come
 * from, after a recovery. Its node waits for an admin.
 *
 * @param r  the record
 */
static void apply_unverified(const at_record *r) {
    at_arena       arena = { 0 };
    at_node_report report;
    if (at_decode_node_report(&arena, r->data, r->len, &report) == AT_OK) {
        at_cluster_node_unverified(cluster, r->id, &report);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TRUST: an admin trusts an unverified node, and tells that admin.
 *
 * @param r  the record
 */
static void apply_trust(const at_record *r) {
    char by[AT_ID_MAX + 1] = "";
    if (r->len <= AT_ID_MAX) {
        memcpy(by, r->data, r->len);
        by[r->len] = 0;
    }
    at_cluster_trust(cluster, r->id, by);
    at_log("%s trusts node %s: its containers are taken over without proof", by, r->id);
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_NODE_TRUST, 0, 1, "");
        }
    }
}

/**
 * Applies R_TASK_STATUS: a worker reported on a task.
 *
 * @param r  the record
 */
static void apply_status(const at_record *r) {
    at_arena       arena = { 0 };
    at_task_status s;
    if (at_decode_task_status(&arena, r->data, r->len, &s) == AT_OK) {
        at_cluster_task_status(cluster, r->id, &s);
        answer_status(r->id, &s);
    }
    at_arena_free(&arena);
}

/**
 * Tells whoever made a claim what became of it.
 *
 * @param to      their link
 * @param result  what became of it
 */
static void send_result(const link *to, const at_claim_result *result) {
    at_buf b = { 0 };
    if (at_encode_claim_result(&b, result) == AT_OK) {
        at_peer_send(to->peer, AT_MSG_CLAIM_RESULT, result->seq, &b);
    }
    at_buf_free(&b);
}

/**
 * Applies R_CLAIM: decides on it, tells the manager, and starts the tasks.
 *
 * @param r  the record
 */
static void apply_claim(const at_record *r) {
    at_arena        arena = { 0 };
    at_claim        claim;
    at_claim_result result;
    if (at_decode_claim(&arena, r->data, r->len, &claim) == AT_OK) {
        /* An admin never says that it has seen how a task ended. */
        at_cluster_claim(cluster, r->id, r->num, &claim, strcmp(r->id, AT_ADMIN_OWNER) != 0, &result);
        /* Every admin shares an owner; they tell results apart by seq. */
        for (const link *l = links; l; l = l->next) {
            int theirs = r->num == 0 ? l->role == AT_ROLE_ADMIN
                                     : l->role == AT_ROLE_MANAGER && at_peer_epoch(l->peer) == r->num && strcmp(at_peer_id(l->peer), r->id) == 0;
            if (theirs) {
                send_result(l, &result);
            }
        }
        for (uint32_t i = 0; result.code == AT_CLAIM_ACCEPTED && i < claim.nplacements; i++) {
            const at_cluster_task *t = at_cluster_find_task(cluster, r->id, claim.placements[i].task.id);
            if (t && t->state == AT_TASK_CLAIMED) {
                send_start(t);
            }
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_STOP: a manager wants a task stopped.
 *
 * @param r  the record
 */
static void apply_stop(const at_record *r) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, r->data, r->len, &m) == AT_OK) {
        const at_cluster_task *t = at_cluster_task_stop(cluster, r->num, &m);
        if (t) {
            send_stop(t);
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_SEEN: a manager knows how a task has ended.
 *
 * @param r  the record
 */
static void apply_seen(const at_record *r) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, r->data, r->len, &m) == AT_OK) {
        at_cluster_task_seen(cluster, r->num, &m);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_DOCUMENT: stores it, and tells whoever sent it and the
 * manager it is for.
 *
 * @param r  the record
 */
static void apply_document(const at_record *r) {
    at_buf empty = { 0 };
    at_cluster_set_document(cluster, r->id, r->data, r->len);
    for (link *l = links; l; l = l->next) {
        if (l->nonce == r->num && strcmp(r->id, AT_LOGINS_DOCUMENT) == 0) {
            login_stored(l);
        } else if (l->nonce == r->num) {
            at_peer_send(l->peer, AT_MSG_DOCUMENT_SET, 0, &empty);
        }
    }

    const link *owner = find_watcher(r->id);
    if (owner) {
        send_own_document(owner);
    }
}

/**
 * Tells an admin how something went.
 *
 * @param l        the admin's link
 * @param type     the message type
 * @param request  what the admin called it
 * @param ok       whether it went well
 * @param message  why not, or what else there is to say
 */
static void send_outcome(const link *l, uint16_t type, uint64_t request, int ok, const char *message) {
    at_master_result m = { ok != 0, message };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, type, request, &b);
    }
    at_buf_free(&b);
}

/**
 * Applies R_SECRET: stores it, and tells whoever sent it and the manager it
 * is for.
 *
 * @param r  the record
 */
static void apply_secret(const at_record *r) {
    at_cluster_set_secret(cluster, r->id, r->data, r->len);
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_SECRET_SET, 0, 1, "");
        }
    }

    const link *owner = find_watcher(r->id);
    if (owner) {
        send_secret(owner);
    }
}

/**
 * Applies R_REMOVE: removes a manager, and tells whoever wanted that.
 *
 * @param r  the record
 */
static void apply_remove(const at_record *r) {
    char   message[64] = "";
    size_t n           = at_cluster_remove_manager(cluster, r->id);
    for (size_t i = 0; i < cluster->ntasks; i++) {
        const at_cluster_task *t = cluster->tasks[i];
        if (strcmp(t->spec.owner, r->id) == 0 && !at_task_final(t->state)) {
            send_stop(t);
        }
    }

    if (n) {
        snprintf(message, sizeof message, n == 1 ? "its task is being stopped" : "its %zu tasks are being stopped", n);
    }
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_MANAGER_REMOVE, 0, 1, message);
        }
    }
}

/**
 * Applies R_NODE_REMOVE: forgets a machine that is gone, and tells whoever
 * wanted that.
 *
 * @param r  the record
 */
static void apply_remove_node(const at_record *r) {
    int removed = at_cluster_remove_node(cluster, r->id);
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_NODE_REMOVE, 0, removed, removed ? "" : "its worker has connected again");
        }
    }
}

/**
 * Reads one block that an admin signed, with their certificate, and finds out
 * who that is. Every master finds the same: it depends on the CA alone.
 *
 * @param data   an encoded at_block_set of one block
 * @param len    its length
 * @param arena  owns what is decoded
 * @param set    set to the block
 * @param who    set to who signed it
 * @param info   set to what it does, and who did it; it points into who
 * @return       nonzero if it is valid
 */
static int read_block(const uint8_t *data, size_t len, at_arena *arena, at_block_set *set, at_signer *who, at_block_info *info) {
    if (at_decode_block_set(arena, data, len, set) != AT_OK || set->nblocks != 1 || set->ncerts != 1) {
        return 0;
    }
    const at_block *b = &set->blocks[0];
    if (!at_block_check(at_net_tls(net), at_net_cluster(net), b, &set->certs[0], who)) {
        return 0;
    }
    *info = (at_block_info){ b->id, b->blocked, b->until, who->id, who->made, b->at };
    return 1;
}

/**
 * Tells watchers of the tasks that were taken over with the proof of a master
 * that is blocked now, and warns about them: an admin should look at them.
 * They stay: see docs/recovery.md.
 *
 * @param id  the ID that was blocked or unblocked
 */
static void doubt_tasks(const char *id) {
    int leading = replica && at_replica_leading(replica);
    for (size_t i = 0; i < cluster->ntasks; i++) {
        const at_cluster_task *t = cluster->tasks[i];
        if (strcmp(t->by, id) != 0) {
            continue;
        }
        on_task_changed(t, NULL);
        if (leading && at_cluster_doubtful(cluster, t) && !at_task_final(t->state)) {
            at_log("warning: task %s/%s was taken over with the proof of master %s, which is blocked now: look at it", t->spec.owner, t->spec.task.id, id);
        }
    }
}

/**
 * Applies R_BLOCK: blocks certificates, or undoes that, and tells whoever
 * wanted it. From here on they are of no use, also to those who are connected.
 *
 * @param r  the record
 */
static void apply_block(const at_record *r) {
    at_arena      arena = { 0 };
    at_block_set  set;
    at_signer     who;
    at_block_info m;
    char          message[256];
    if (!read_block(r->data, r->len, &arena, &set, &who, &m)) {
        at_arena_free(&arena);
        return;
    }
    at_cluster_block(cluster, &m, &set.blocks[0], &set.certs[0]);
    doubt_tasks(m.id);
    size_t n = disconnect_blocked();
    if (r->num == blocking) {
        blocking = 0;
    }
    if (replica && at_replica_leading(replica)) {
        at_log("%s %s the certificates for %s", m.by, m.blocked ? "blocked" : "unblocked", m.id);
        send_block_set(NULL);
    }

    if (!m.blocked) {
        snprintf(message, sizeof message, "%s is not blocked any more", m.id);
    } else if (strcmp(m.id, m.by) == 0) {
        snprintf(message, sizeof message, "%s is blocked, except for the certificate that you use now and newer ones; %zu disconnected", m.id, n);
    } else {
        snprintf(message, sizeof message, "%s is blocked: no certificate made for it until now works any more; %zu disconnected", m.id, n);
    }
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_BLOCK, 0, 1, message);
        }
    }
    at_arena_free(&arena);
}

/**
 * Replaces the blocks by the history that a recovery starts from, and keeps
 * that: task proofs are checked against it. Every master finds the same in it:
 * what is valid depends on the CA alone.
 *
 * @param history  the history
 */
static void start_history(const at_block_set *history) {
    if (at_encode_block_set(&cluster->history, history) != AT_OK) {
        at_die("the journal holds a block history that is not valid");
    }
    at_cluster_clear_blocks(cluster);
    for (uint32_t i = 0; i < history->nblocks; i++) {
        const at_block *b    = &history->blocks[i];
        const at_cert  *cert = at_block_cert(history, b);
        at_signer       who;
        if (at_block_check(at_net_tls(net), at_net_cluster(net), b, cert, &who)) {
            at_block_info info = { b->id, b->blocked, b->until, who.id, who.made, b->at };
            at_cluster_block(cluster, &info, b, cert);
        }
    }
}

/**
 * Applies R_RECOVERY: this is a new instance of the cluster, which every node
 * has to join. Tells whoever recovered it. See docs/recovery.md.
 *
 * @param r  the record
 */
static void apply_recovery(const at_record *r) {
    uint64_t     now   = uv_now(at_net_loop(net));
    at_arena     arena = { 0 };
    at_recovered m;
    at_buf       chain = { 0 };
    if (at_decode_recovered(&arena, r->data, r->len, &m) != AT_OK || at_encode_chain(&chain, &m.chain) != AT_OK || !at_cluster_recover(cluster, chain.data, chain.len)) {
        at_die("the journal holds a recovery that is not valid");
    }
    start_history(&m.history);
    at_buf_free(&chain);
    at_arena_free(&arena);
    if (r->num > (uint64_t)cluster->version) {
        at_cluster_set_version(cluster, r->num);
    }
    for (size_t i = 0; i < cluster->nnodes; i++) {
        cluster->nodes[i]->down_since = now;
    }

    const at_recovery *last = &cluster->chain.statements[cluster->chain.n - 1];
    at_log("cluster %s is recovering, as instance %016llx, generation %llu: claims are refused until that is done", last->cluster,
           (unsigned long long)last->instance, (unsigned long long)last->generation);
    for (const link *l = links; l; l = l->next) {
        if (recovering && l->nonce == recovering) {
            send_outcome(l, AT_MSG_RECOVER, 0, 1, "");
        }
    }
    recovering = 0;
    tell_recovery();
}

/**
 * Applies R_RECOVERED: claims may be made again. Tells whoever said so.
 *
 * @param r  the record
 */
static void apply_recovered(const at_record *r) {
    if (cluster->recovering) {
        at_log("the recovery is done: claims are accepted again");
    }
    cluster->recovering = 0;
    for (const link *l = links; l; l = l->next) {
        if (l->nonce == r->num) {
            send_outcome(l, AT_MSG_RECOVERED, 0, 1, "");
        }
    }
    tell_recovery();
}

/**
 * Applies a part of a snapshot.
 *
 * @param r  the record
 */
static void load_record(const at_record *r) {
    if (!at_cluster_load(cluster, r->type - R_SAVED, r->id, r->num, r->data, r->len)) {
        at_die("the saved state is not valid");
    }
    at_node *n = at_cluster_node(cluster, r->id);
    if (n) {
        n->down_since = uv_now(at_net_loop(net));
    }
}

/**
 * Saves a part of a snapshot.
 *
 * @param kind  an at_saved_kind
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 * @param ctx   the buffer
 */
static void save_record(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    at_record r = { (uint16_t)(R_SAVED + kind), num, id, data, len };
    at_record_write(ctx, &r);
}

/**
 * Saves the cluster state.
 *
 * @param out  the buffer to add it to
 * @param ctx  not used
 */
static void on_save(at_buf *out, void *ctx) {
    (void)ctx;
    at_cluster_save(cluster, save_record, out);
}

/**
 * Creates the cluster state, without anything in it.
 */
static void create_cluster(void) {
    at_cluster_events events = { on_node_changed, on_task_changed, NULL };
    cluster                  = at_cluster_create(&events);
}

/**
 * Replaces the cluster state.
 *
 * @param data  a saved one
 * @param len   its length
 * @param ctx   not used
 */
static void on_restore(const uint8_t *data, size_t len, void *ctx) {
    (void)ctx;
    at_record r;
    char      id[AT_RECORD_ID_MAX + 1];
    at_cluster_free(cluster);
    create_cluster();
    while (len) {
        if (!at_record_read(&data, &len, &r, id) || r.type < R_SAVED) {
            at_die("the saved state is not valid");
        }
        load_record(&r);
    }
    disconnect_blocked();
}

/**
 * Applies R_VERSION. The version never goes down: an old record may come late.
 * What is in an older version is not kept: a later program
 * may not be able to read it.
 *
 * @param r  the record
 */
static void apply_version(const at_record *r) {
    if (r->num <= (uint64_t)cluster->version) {
        return;
    }
    at_cluster_set_version(cluster, r->num);
    if (replica) {
        at_replica_compact(replica);
    }
}

/**
 * Checks whether we can read the records after an old one.
 *
 * @param r    the record
 * @param ctx  not used
 */
static void on_check(const at_record *r, void *ctx) {
    (void)ctx;
    if (r->type == R_VERSION || r->type == R_RECOVERY) {
        at_cluster_check_version(r->num);
    }
}

/**
 * Applies a record that has been committed. Also runs for old records, after
 * a start.
 *
 * @param r    the record
 * @param ctx  not used
 */
static void on_commit(const at_record *r, void *ctx) {
    (void)ctx;
    at_node *n;
    cluster->revision++;
    switch (r->type) {
    case R_ADMIT:
        apply_admit(r);
        break;
    case R_NODE_UP:
        apply_node_up(r);
        break;
    case R_ADOPT:
        apply_adopt(r);
        break;
    case R_NODE_UNVERIFIED:
        apply_unverified(r);
        break;
    case R_TRUST:
        apply_trust(r);
        break;
    case R_NODE_DOWN:
        at_cluster_node_down(cluster, r->id);
        if ((n = at_cluster_node(cluster, r->id)) != NULL) {
            n->down_since = uv_now(at_net_loop(net));
        }
        break;
    case R_NODE_LOST:
        at_cluster_node_lost(cluster, r->id);
        break;
    case R_NODE_REMOVE:
        apply_remove_node(r);
        break;
    case R_TASK_STATUS:
        apply_status(r);
        break;
    case R_CLAIM:
        apply_claim(r);
        break;
    case R_TASK_STOP:
        apply_stop(r);
        break;
    case R_TASK_SEEN:
        apply_seen(r);
        break;
    case R_DOCUMENT:
        apply_document(r);
        break;
    case R_SECRET:
        apply_secret(r);
        break;
    case R_REMOVE:
        apply_remove(r);
        break;
    case R_BLOCK:
        apply_block(r);
        break;
    case R_VERSION:
        apply_version(r);
        break;
    case R_RECOVERY:
        apply_recovery(r);
        break;
    case R_RECOVERED:
        apply_recovered(r);
        break;
    default:
        at_die("unknown journal record %d", r->type);
    }
}

/**
 * Records a change. It takes effect once most masters have it. If we do not
 * lead any more nothing happens: whoever asked will ask the new leader.
 *
 * @param type  the kind of record
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 */
static void commit(int type, const char *id, uint64_t num, const void *data, size_t len) {
    at_record r = { (uint16_t)type, num, id, data, len };
    at_replica_propose(replica, &r);
}

/* ---- leading ---- */

/* Since when, while we lead, a newer version of what we save has been possible;
 * or 0. Only the leader looks at its clock: the others go by the record. */
static uint64_t possible_since;

/**
 * Sends a peer to the leader.
 *
 * @param p  the peer
 */
static void send_to_leader(at_peer *p) {
    at_peer_reject(p, AT_REJECT_NOT_LEADER, at_replica_leader_address(replica), "this master is not the leader");
}

/**
 * Starts leading. All workers will connect to us, so until then no node is up.
 */
static void start_leading(void) {
    at_log("leading cluster %s: %zu nodes, %zu tasks", at_net_cluster(net), cluster->nnodes, cluster->ntasks);
    for (size_t i = 0; i < cluster->nnodes; i++) {
        at_node *n    = cluster->nodes[i];
        n->down_since = uv_now(at_net_loop(net));
        if (n->status == AT_NODE_UP) {
            commit(R_NODE_DOWN, n->id, 0, NULL, 0);
        }
    }
}

static void tell_masters(void);

/**
 * Called when we have become the leader, or are it no longer.
 *
 * @param leading  which of these
 * @param ctx      not used
 */
static void on_lead(int leading, void *ctx) {
    (void)ctx;
    blocking       = 0;
    recovering     = 0;
    possible_since = 0; /* we do not know what happens while we do not lead */
    if (leading) {
        /* Workers and managers check which instance of the cluster we lead:
         * the number Raft gave it, which a recovery chose. */
        at_server_set_instance(server, at_replica_members(replica)->cluster, cluster->chain.n, cluster->chain.statements);
        at_heard_clear(&heard);
        tell_masters();
        start_leading();
        send_keys();
        return;
    }
    for (const link *l = links; l; l = l->next) {
        if (l->role != AT_ROLE_MASTER) {
            send_to_leader(l->peer);
        }
    }
}

/* ---- joining an instance that was recovered ----
 *
 * See docs/recovery.md. A worker's tasks are taken over before its node counts
 * as up, or managers would start them again. */

/**
 * Asks a worker for its tasks, and to report again.
 *
 * @param l  its link
 */
static void ask_records(link *l) {
    at_buf none = { 0 };
    l->asked    = 1;
    at_peer_send(l->peer, AT_MSG_RECORDS, 0, &none);
}

/**
 * Forgets what a worker sent of its tasks, and its report.
 *
 * @param l  its link
 */
static void forget_records(link *l) {
    for (size_t i = 0; i < l->nrecords; i++) {
        at_buf_free(&l->records[i]);
    }
    free(l->records);
    l->records  = NULL;
    l->nrecords = 0;
    at_buf_free(&l->report);
}

/**
 * Decides whether a worker's report has to wait: its node has containers, and
 * has not joined this instance since it was recovered. It is asked for its
 * tasks first, and reports again after them.
 *
 * @param l  its link
 * @param m  its report
 * @return   nonzero if it has to
 */
static int must_wait(link *l, const at_node_report *m) {
    const char    *id = at_peer_id(l->peer);
    const at_node *n  = at_cluster_node(cluster, id);
    if (!cluster->chain.n || (n && n->joined) || l->asked || !m->ntasks) {
        return 0;
    }
    at_log("node %s has %u containers; taking them over", id, (unsigned)m->ntasks);
    ask_records(l);
    return 1;
}

/**
 * Says why a task that a worker sent cannot be taken over: see
 * docs/recovery.md. The worker must come from an instance before ours, and the
 * task must have the proof of a master of this cluster, made for this node.
 * That master's certificate must be valid now, and not blocked by the history
 * that the recovery started from; blocks that came after do not count.
 *
 * @param l    the worker's link
 * @param m    the task
 * @param who  set to the master that signed it
 * @return     NULL, or why not
 */
static const char *check_record(const link *l, const at_task_proof *m, at_signer *who) {
    const at_instance *in      = at_peer_instance(l->peer);
    uint64_t           current = at_replica_members(replica)->cluster;
    at_arena           arena   = { 0 };
    at_block_set       history = { 0 };
    const char        *why     = NULL;
    if (!is_before(in->instance) && !is_before(in->from)) {
        why = "its worker cannot show that it comes from an instance of this cluster";
    } else if (!at_proof_check(at_net_tls(net), at_net_cluster(net), at_peer_id(l->peer), m, who)) {
        why = "it has no valid proof that a master of this cluster gave it to this node";
    } else if ((uint64_t)time(NULL) > who->expires) {
        why = "the certificate of the master that signed it has expired";
    } else if (m->instance != current && !is_before(m->instance)) {
        why = "a master of another instance signed it";
    } else if (at_decode_block_set(&arena, cluster->history.data, cluster->history.len, &history) == AT_OK && at_block_set_blocks(&history, who->id, who->made)) {
        why = "the master that signed it was blocked when the cluster was recovered";
    }
    at_arena_free(&arena);
    return why;
}

/**
 * Records that a node has a task, which is taken over.
 *
 * @param node  the node
 * @param m     the task, and whose proof it had
 */
static void commit_adopt(const char *node, const at_adopt *m) {
    at_buf b = { 0 };
    if (at_encode_adopt(&b, m) == AT_OK) {
        commit(R_ADOPT, node, 0, b.data, b.len);
    }
    at_buf_free(&b);
}

/**
 * Takes over a task that a worker sent, if it may be. One that cannot be makes
 * its node unverified, unless an admin trusts it. One that is known already
 * is left alone.
 *
 * @param l  the worker's link
 * @param m  the task
 */
static void take_record(link *l, const at_task_proof *m) {
    const char            *node  = at_peer_id(l->peer);
    const at_node         *n     = at_cluster_node(cluster, node);
    const at_cluster_task *known = at_cluster_find_task(cluster, m->start.owner, m->start.task.id);
    at_adopt               a     = { m->start, "", 0 };
    at_signer              who;
    if (known) {
        if (strcmp(known->node->id, node) != 0) {
            at_log("warning: node %s has a container of task %s/%s, which node %s has: it is left alone", node, m->start.owner, m->start.task.id, known->node->id);
        }
        return;
    }
    if (l->trusted || (n && n->trusted_by[0])) {
        commit_adopt(node, &a);
        return;
    }

    const char *why = check_record(l, m, &who);
    if (why) {
        at_log("warning: task %s/%s on node %s is not taken over: %s", m->start.owner, m->start.task.id, node, why);
        l->unverified = 1;
        return;
    }
    a.by      = who.id;
    a.by_made = who.made;
    if (at_cluster_is_blocked(cluster, who.id, who.made)) {
        at_log("warning: task %s/%s on node %s is taken over, but master %s, which signed it, was blocked after the recovery: look at it", m->start.owner, m->start.task.id, node, who.id);
    }
    commit_adopt(node, &a);
}

/**
 * Handles a task that a worker sent after we asked, and keeps it in case an
 * admin trusts the node.
 *
 * @param l      the worker's link
 * @param f      the message, an at_task_proof
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_record(link *l, const at_frame *f, at_arena *arena) {
    at_task_proof m;
    if (f->len > AT_MAX_RECORD || at_decode_task_proof(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    /* After the report it is the answer to a question that we asked twice. */
    if (l->reported) {
        return 1;
    }
    if (l->nrecords < AT_MAX_REPORTED_TASKS) {
        l->records = at_xrealloc(l->records, (l->nrecords + 1) * sizeof *l->records);
        at_buf *b  = &l->records[l->nrecords++];
        *b         = (at_buf){ 0 };
        at_buf_add(b, f->data, f->len);
    }
    take_record(l, &m);
    return 1;
}

/**
 * Checks whether a worker sent a task for a container.
 *
 * @param l      its link
 * @param s      a container, from its report
 * @param arena  owns what is decoded
 * @return       nonzero if it did
 */
static int has_record(const link *l, const at_task_status *s, at_arena *arena) {
    for (size_t i = 0; i < l->nrecords; i++) {
        at_task_proof m;
        if (at_decode_task_proof(arena, l->records[i].data, l->records[i].len, &m) == AT_OK && strcmp(m.start.owner, s->task.owner) == 0 && strcmp(m.start.task.id, s->task.id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Counts the containers that run and do not say which task they are: their
 * label is missing, or of an older version. Managers would see them as gone
 * if the node were up.
 *
 * @param l  the worker's link
 * @param m  its report
 * @return   how many
 */
static uint32_t count_unknown(const link *l, const at_node_report *m) {
    at_arena arena = { 0 };
    uint32_t n     = 0;
    for (uint32_t i = 0; i < m->ntasks; i++) {
        const at_task_status *s = &m->tasks[i];
        if (s->state == AT_TASK_RUNNING && !at_cluster_find_task(cluster, s->task.owner, s->task.id) && !has_record(l, s, &arena)) {
            n++;
        }
    }
    at_arena_free(&arena);
    return n;
}

/**
 * Decides, after a worker sent its tasks and reported again, whether its node
 * waits for an admin: it cannot show where some of its containers come from.
 * If so, records that. See docs/recovery.md.
 *
 * @param l  its link
 * @param f  its report
 * @param m  that, decoded
 * @return   nonzero if it waits
 */
static int hold(link *l, const at_frame *f, const at_node_report *m) {
    const char    *id = at_peer_id(l->peer);
    const at_node *n  = at_cluster_node(cluster, id);
    if (!l->asked || l->trusted || (n && n->trusted_by[0]) || (!l->unverified && !count_unknown(l, m))) {
        return 0;
    }

    at_log("warning: node %s cannot show where all its containers come from; it is unverified until an admin decides: atlas nodes trust %s", id, id);
    l->unverified = 1;
    l->report.len = 0;
    at_buf_add(&l->report, f->data, f->len);
    commit(R_NODE_UNVERIFIED, id, 0, f->data, f->len);
    return 1;
}

static int block_fits(const at_block_set *m);

/**
 * Records one block that a worker brought late, if it is valid and newer than
 * what we have for its ID, as a block that an admin makes now.
 *
 * @param node  the worker's node
 * @param set   what it brought
 * @param b     one block of that
 */
static void take_late_block(const char *node, const at_block_set *set, const at_block *b) {
    const at_cert         *cert = at_block_cert(set, b);
    const at_stored_block *last = at_cluster_find_block(cluster, b->id);
    at_signer              who;
    if (!at_block_check(at_net_tls(net), at_net_cluster(net), b, cert, &who) || !at_block_in_time(b, &who, (uint64_t)time(NULL))) {
        return;
    }
    if ((last && last->at >= b->at) || at_cluster_is_blocked(cluster, who.id, who.made)) {
        return;
    }

    at_block_set one = { (at_block *)(uintptr_t)b, 1, (at_cert *)(uintptr_t)cert, 1 };
    at_buf       e   = { 0 };
    if (block_fits(&one) && at_encode_block_set(&e, &one) == AT_OK) {
        at_log("node %s brought a block that the recovery did not have: %s %s by %s", node, b->blocked ? "blocking" : "unblocking", b->id, who.id);
        commit(R_BLOCK, "", 0, e.data, e.len);
    }
    at_buf_free(&e);
}

/**
 * Takes the blocks that a worker brought after a recovery, which it kept from
 * an instance before: the recovery may have missed them. They apply from now
 * on; they do not change the recovery's history. See docs/recovery.md.
 *
 * @param l  the worker's link
 * @param f  the message, an at_block_set
 */
static void take_late_blocks(const link *l, const at_frame *f) {
    const at_instance *in    = at_peer_instance(l->peer);
    at_arena           arena = { 0 };
    at_block_set       m;
    if (cluster->chain.n && (is_before(in->instance) || is_before(in->from)) && at_decode_block_set(&arena, f->data, f->len, &m) == AT_OK) {
        for (uint32_t i = 0; i < m.nblocks; i++) {
            take_late_block(at_peer_id(l->peer), &m, &m.blocks[i]);
        }
    }
    at_arena_free(&arena);
}

/**
 * Notes what a worker says about itself while no master leads, for a recovery.
 * It is told to try again later.
 *
 * @param p  the worker
 */
static void listen_to(const at_peer *p) {
    const at_instance *in = at_peer_instance(p);
    if (at_replica_has_leader(replica)) {
        return;
    }
    int valid = !in->instance || at_chain_valid(at_net_tls(net), at_net_cluster(net), in->instance, in->generation, in->chain, in->nchain);
    at_heard_note(&heard, at_peer_id(p), in, at_peer_containers(p), valid);
    at_heard_blocks(&heard, at_net_tls(net), at_net_cluster(net), &in->blocks);
}

/* ---- upgrading ---- */

/**
 * Tells the version of what the masters save.
 *
 * @return  the version, or 0 if they have not agreed on one yet
 */
static int get_version(void) {
    return cluster->version;
}

/**
 * The same, for the replica.
 *
 * @param ctx  not used
 * @return     the version
 */
static int on_version(void *ctx) {
    (void)ctx;
    return get_version();
}

/**
 * Tells the newest version of what they save that all masters know.
 *
 * @return  the version, or 0 if one of them is not connected
 */
static int common_version(void) {
    const at_raft_members *list    = at_replica_members(replica);
    int                    version = AT_STATE_VERSION;
    for (size_t i = 0; i < list->n; i++) {
        const link *l = find_peer(AT_ROLE_MASTER, list->members[i].id);
        if (strcmp(list->members[i].id, options.id) == 0) {
            continue;
        }
        int theirs = l ? at_peer_program(l->peer)->state : 0;
        version    = theirs < version ? theirs : version;
    }
    return version;
}

/**
 * Lets all masters save in a newer version, if each of them knows it and
 * nobody needs to go back to the program from before: the upgrade has ended
 * well, some time ago. A new cluster has nothing to go back to.
 *
 * @param now  the time
 */
static void raise_version(uint64_t now) {
    int version = common_version();
    if (version <= cluster->version || !at_rollout_settled()) {
        possible_since = 0;
        return;
    }
    possible_since = possible_since ? possible_since : now;
    if (!cluster->version || now - possible_since >= GO_BACK_MS) {
        at_log("saving in version %d from now on", version);
        commit(R_VERSION, "", (uint64_t)version, NULL, 0);
        possible_since = 0;
    }
}

/**
 * Lists all servers of the cluster, for upgrades.
 *
 * @param n  set to how many
 * @return   the servers, to be freed
 */
static at_rollout_server *list_servers(size_t *n) {
    const at_raft_members *list  = at_replica_members(replica);
    size_t                 total = list->n + cluster->nnodes;
    for (const link *l = links; l; l = l->next) {
        total++;
    }

    at_rollout_server *all = at_xcalloc(total + 1, sizeof *all);
    *n                     = 0;
    for (size_t i = 0; i < list->n; i++) {
        const char *id = list->members[i].id;
        const link *l  = find_peer(AT_ROLE_MASTER, id);
        all[(*n)++]    = (at_rollout_server){ AT_ROLE_MASTER, id, l ? l->peer : NULL, strcmp(id, options.id) == 0, at_replica_heard(replica, id) };
    }
    for (size_t i = 0; i < cluster->nnodes; i++) {
        const link *l = find_worker(cluster->nodes[i]->id);
        all[(*n)++]   = (at_rollout_server){ AT_ROLE_WORKER, cluster->nodes[i]->id, l ? l->peer : NULL, 0, l && l->reported };
    }
    for (const link *l = links; l; l = l->next) {
        if (l->role == AT_ROLE_MANAGER && is_accepted(l)) {
            all[(*n)++] = (at_rollout_server){ AT_ROLE_MANAGER, at_peer_id(l->peer), l->peer, 0, 1 };
        }
    }
    return all;
}

/**
 * Stops, to be started again as the new program.
 */
static void restart(void) {
    stopping = 1;
    at_net_stop(net);
}

/**
 * Handles a message from another master that is not about Raft.
 *
 * @param c    the session with it
 * @param f    the message
 * @param ctx  not used
 */
static void on_master_message(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    if (f->type == AT_MSG_KEY) {
        at_logins_set_key(f->data, f->len);
    } else if (at_updater_message(net, c, f) == AT_UPDATER_RESTART) {
        restart();
    }
}

/* ---- adding and removing masters ---- */

/**
 * Tells an admin how a change of masters went.
 *
 * @param l      the admin's link
 * @param error  what went wrong, or NULL
 */
static void answer_change(link *l, const char *error) {
    at_master_result m = { error == NULL, error ? error : "" };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_MASTER_RESULT, l->request, &b);
    }
    at_buf_free(&b);
    l->change = 0;
}

/**
 * Tells the server who the masters are, so that workers and managers can find
 * them again.
 */
static void tell_masters(void) {
    const at_raft_members *list = at_replica_members(replica);
    at_master              all[AT_MAX_MASTERS];
    for (size_t i = 0; i < list->n; i++) {
        all[i] = (at_master){ list->members[i].id, list->members[i].addr, (uint8_t)(list->members[i].voter != 0), AT_MASTER_DOWN };
    }
    at_server_set_masters(server, all, (uint32_t)list->n);

    /* We keep them too, with the cluster, once the journal has one. */
    int changed = list->cluster && (at_instance_set_masters(&kept, all, (uint32_t)list->n) || kept.instance != list->cluster);
    if (instance_file && changed) {
        kept.instance = list->cluster;
        if (!at_instance_save(&kept, instance_file)) {
            at_log("cannot write %s", instance_file);
        }
    }
}

/**
 * Called when a list of masters has been committed.
 *
 * @param index  the number of its entry
 * @param ctx    not used
 */
static void on_masters(uint64_t index, void *ctx) {
    (void)ctx;
    tell_masters();
    for (link *l = links; l; l = l->next) {
        if (l->change == index) {
            answer_change(l, NULL);
        }
    }
}

/**
 * Sends a message to a master that has connected to us.
 *
 * @param id   the master's ID
 * @param b    the message
 * @param ctx  not used
 */
static void send_to_master(const char *id, const at_buf *b, void *ctx) {
    (void)ctx;
    for (const link *l = links; l; l = l->next) {
        if (l->role == AT_ROLE_MASTER && is_accepted(l) && strcmp(at_peer_id(l->peer), id) == 0) {
            at_peer_send(l->peer, AT_MSG_RAFT, 0, b);
        }
    }
}

/**
 * Checks whether a name is for the masters' own documents.
 *
 * @param name  the name
 * @return      nonzero if it is
 */
static int is_reserved(const char *name) {
    return strncmp(name, AT_RESERVED, strlen(AT_RESERVED)) == 0;
}

/**
 * Handles a message about a document. A manager may only replace its own.
 *
 * @param l      the link of who sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int about_document(const link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (is_reserved(m.name) || (l->role != AT_ROLE_ADMIN && strcmp(m.name, at_peer_id(l->peer)) != 0)) {
        return 0;
    }
    if (f->type == AT_MSG_DOCUMENT_GET) {
        send_document(l->peer, AT_MSG_DOCUMENT_GET, f->request_id, m.name, at_cluster_document(cluster, m.name));
    } else if (m.len) {
        at_log("storing a new document for %s", m.name);
        commit(R_DOCUMENT, m.name, l->nonce, m.data, m.len);
    }
    return f->type == AT_MSG_DOCUMENT_GET || m.len;
}

/**
 * Handles an admin's secret for a manager. Nobody can ask for it.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int set_secret(const link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || is_reserved(m.name) || !m.len) {
        return 0;
    }
    at_log("storing a new secret for %s", m.name);
    commit(R_SECRET, m.name, l->nonce, m.data, m.len);
    return 1;
}

/**
 * Encrypts the login that an admin wants stored, and stores it.
 *
 * @param l  the admin's link
 */
static void store_login(link *l) {
    at_arena arena = { 0 };
    at_buf   b     = { 0 };
    at_login m;
    if (!at_logins_key() && at_logins_make_key()) {
        send_keys();
    }

    int ok = at_decode_login(&arena, l->login.data, l->login.len, &m) == AT_OK;
    ok     = ok && at_logins_change(at_cluster_document(cluster, AT_LOGINS_DOCUMENT), &m, &b);
    if (ok) {
        at_log("storing the login for %s", m.registry);
        commit(R_DOCUMENT, AT_LOGINS_DOCUMENT, l->nonce, b.data, b.len);
    } else {
        answer_login(l, 0, "the master cannot encrypt it");
    }
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Lets a worker check the login that an admin wants stored.
 *
 * @param l  the admin's link
 * @return   nonzero if there is a worker that does
 */
static int check_login(link *l) {
    for (const link *w = links; w; w = w->next) {
        if (w->role == AT_ROLE_WORKER && w->reported && is_accepted(w)) {
            snprintf(l->login_node, sizeof l->login_node, "%s", at_peer_id(w->peer));
            at_peer_send(w->peer, AT_MSG_LOGIN_CHECK, l->nonce, &l->login);
            return 1;
        }
    }
    return 0;
}

/**
 * Checks whether a login is stored already; or, for one to be removed, whether
 * it is not.
 *
 * @param m  the login
 * @return   nonzero if so
 */
static int has_login(const at_login *m) {
    struct yyjson_doc *all  = at_logins_open(at_cluster_document(cluster, AT_LOGINS_DOCUMENT));
    at_login           have = at_logins_find(all, m->registry);
    int                same = strcmp(have.username, m->username) == 0 && strcmp(have.password, m->password) == 0;
    at_logins_close(all);
    return same;
}

/**
 * Handles an admin's login for a registry, or the wish to remove it.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int set_login(link *l, const at_frame *f, at_arena *arena) {
    at_login m;
    if (l->login.len || at_decode_login(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    l->login_request = f->request_id;
    at_buf_add(&l->login, f->data, f->len);

    if (has_login(&m)) {
        answer_login(l, 1, "");
    } else if (!*m.username || !check_login(l)) {
        store_login(l);
    }
    return 1;
}

/**
 * Handles a worker's answer whether a login works.
 *
 * @param node   the worker's node
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int login_checked(const char *node, const at_frame *f, at_arena *arena) {
    at_master_result m;
    if (at_decode_master_result(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    link *l = links;
    while (l && (l->nonce != f->request_id || strcmp(l->login_node, node) != 0)) {
        l = l->next;
    }
    if (l && m.ok) {
        store_login(l);
    } else if (l) {
        answer_login(l, 0, m.message);
    }
    return 1;
}

/**
 * Gives a worker the login for the image of one of its tasks.
 *
 * @param l      the worker's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int give_login(const link *l, const at_frame *f, at_arena *arena) {
    at_task_ref m;
    char        registry[AT_REGISTRY_MAX + 1] = "docker.io";
    if (at_decode_task_ref(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    /* It gets no more than it needs. */
    const at_cluster_task *t   = at_cluster_find_task(cluster, m.owner, m.id);
    struct yyjson_doc     *all = NULL;
    if (t && strcmp(t->node->id, at_peer_id(l->peer)) == 0) {
        at_image_registry(t->spec.task.image, registry);
        all = at_logins_open(at_cluster_document(cluster, AT_LOGINS_DOCUMENT));
    }

    at_login login = at_logins_find(all, registry);
    at_buf   b     = { 0 };
    if (at_encode_login(&b, &login) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOGIN, f->request_id, &b);
    }
    at_buf_free(&b);
    at_logins_close(all);
    return 1;
}

/**
 * Tells admins whose login was being checked by a worker that has gone.
 *
 * @param node  its node
 */
static void stop_login_checks(const char *node) {
    for (link *l = links; l && !stopping; l = l->next) {
        if (strcmp(l->login_node, node) == 0) {
            answer_login(l, 0, "the machine that was checking it has gone; try again");
        }
    }
}

/**
 * Answers an admin's question whether a manager is connected.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int about_manager(const link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    send_outcome(l, AT_MSG_MANAGER, f->request_id, find_peer(AT_ROLE_MANAGER, m.name) != NULL, "");
    return 1;
}

/**
 * Adds a manager to a list, if it is connected or has something in the
 * cluster.
 *
 * @param list  the list, with room for it
 * @param id    its ID
 */
static void add_manager(at_manager_list *list, const char *id) {
    at_manager_info *m    = &list->managers[list->nmanagers];
    int              some = at_cluster_manager(cluster, id, m);
    m->connected          = find_peer(AT_ROLE_MANAGER, id) != NULL;
    if ((some || m->connected) && list->nmanagers < AT_MAX_MANAGERS) {
        list->nmanagers++;
    }
}

/**
 * Lists the managers for an admin.
 *
 * @param l  the admin's link
 * @param f  the message
 */
static void list_managers(const link *l, const at_frame *f) {
    at_manager_list list = { 0 };
    at_buf          b    = { 0 };
    size_t          i;
    int             role;
    const char     *id;
    uint64_t        epoch;
    list.managers = at_xcalloc(AT_MAX_MANAGERS + 1, sizeof *list.managers);

    /* All that have ever connected are there; and some only have a text. */
    for (i = 0; at_fence_get(cluster->fence, i, &role, &id, &epoch); i++) {
        if (role == AT_ROLE_MANAGER) {
            add_manager(&list, id);
        }
    }
    for (i = 0; i < cluster->ndocuments; i++) {
        uint32_t k = 0;
        id         = cluster->documents[i].name;
        while (k < list.nmanagers && strcmp(list.managers[k].id, id) != 0) {
            k++;
        }
        if (k == list.nmanagers && !is_reserved(id)) {
            add_manager(&list, id);
        }
    }

    if (at_encode_manager_list(&b, &list) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_MANAGERS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(list.managers);
}

/**
 * Handles an admin's wish to remove a manager. Not while it is connected, as it
 * would start everything again.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int remove_manager(const link *l, const at_frame *f, at_arena *arena) {
    at_document     m;
    at_manager_info info;
    char            why[256] = "";
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || is_reserved(m.name)) {
        return 0;
    }

    const link *there = find_peer(AT_ROLE_MANAGER, m.name);
    if (there) {
        char where[64];
        at_peer_address(there->peer, where, sizeof where);
        snprintf(why, sizeof why, "it is running, at %s, and would start everything again; stop it first, or block it: atlas cert block %s", where, m.name);
    } else if (strcmp(m.name, AT_ADMIN_OWNER) == 0 || !at_cluster_manager(cluster, m.name, &info)) {
        snprintf(why, sizeof why, "there is no such manager");
    }

    if (*why) {
        send_outcome(l, AT_MSG_MANAGER_REMOVE, f->request_id, 0, why);
    } else {
        at_log("removing manager %s", m.name);
        commit(R_REMOVE, m.name, l->nonce, NULL, 0);
    }
    return 1;
}

/**
 * Handles a request to forget a machine that is gone: only while its worker is
 * not connected. See docs/setup.md.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int remove_node(const link *l, const at_frame *f, at_arena *arena) {
    at_document    m;
    const at_node *n;
    const char    *why = NULL;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    if ((n = at_cluster_node(cluster, m.name)) == NULL || n->status == AT_NODE_REMOVED) {
        why = "there is no such node";
    } else if (n->status == AT_NODE_UP || find_peer(AT_ROLE_WORKER, m.name)) {
        why = "its worker is connected; stop it first, or block it: atlas cert block NODE";
    }

    if (why) {
        send_outcome(l, AT_MSG_NODE_REMOVE, f->request_id, 0, why);
    } else {
        at_log("removing node %s", m.name);
        commit(R_NODE_REMOVE, m.name, l->nonce, NULL, 0);
    }
    return 1;
}

/**
 * Finds the worker of an unverified node, which says what it has.
 *
 * @param node  the node
 * @param why   set to why there is none
 * @return      its link, or NULL
 */
static link *unverified_worker(const char *node, const char **why) {
    const at_node *n = at_cluster_node(cluster, node);
    link          *w = find_worker(node);
    if (!n || n->status != AT_NODE_UNVERIFIED) {
        *why = "the node is not unverified";
    } else if (!w || !w->unverified || !w->report.len) {
        *why = "its worker is not connected; it has to be, to say what it has";
    }
    return *why ? NULL : w;
}

/**
 * Lists the tasks that trusting a node would take over: those that its
 * worker sent, and that we do not know yet.
 *
 * @param w      the worker's link
 * @param arena  owns what is decoded
 * @param out    set to the list; its tasks are to be freed
 */
static void list_records(const link *w, at_arena *arena, at_trust_list *out) {
    at_node_report report;
    out->tasks = at_xcalloc(w->nrecords + 1, sizeof *out->tasks);
    for (size_t i = 0; i < w->nrecords; i++) {
        at_task_proof m;
        if (at_decode_task_proof(arena, w->records[i].data, w->records[i].len, &m) == AT_OK && !at_cluster_find_task(cluster, m.start.owner, m.start.task.id)) {
            out->tasks[out->ntasks++] = m.start;
        }
    }
    if (at_decode_node_report(arena, w->report.data, w->report.len, &report) == AT_OK) {
        out->others = count_unknown(w, &report);
    }
}

/**
 * Tells an admin which containers trusting a node would take over.
 *
 * @param l      the admin's link
 * @param f      the message, an at_document named after the node
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int list_containers(const link *l, const at_frame *f, at_arena *arena) {
    at_document   m;
    at_trust_list list = { "", NULL, 0, 0 };
    const char   *why  = NULL;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const link *w = unverified_worker(m.name, &why);
    if (w) {
        list_records(w, arena, &list);
    } else {
        list.why = why;
    }
    at_buf b = { 0 };
    if (at_encode_trust_list(&b, &list) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_NODE_CONTAINERS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(list.tasks);
    return 1;
}

/**
 * Trusts an unverified node, as an admin says: its containers become tasks of
 * this cluster without proof, and the node is up. See docs/recovery.md. The
 * worker is asked again, so that what is taken over is what it has now.
 *
 * @param l      the admin's link
 * @param f      the message, an at_document named after the node
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int trust_node(const link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    const char *why = NULL;
    const char *by  = at_peer_id(l->peer);
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    link *w = unverified_worker(m.name, &why);
    if (!w) {
        send_outcome(l, AT_MSG_NODE_TRUST, f->request_id, 0, why);
        return 1;
    }

    /* Recorded first, so that a leader that takes over after a crash still knows. */
    commit(R_TRUST, m.name, l->nonce, by, strlen(by));
    w->trusted    = 1;
    w->unverified = 0;
    forget_records(w);
    ask_records(w);
    return 1;
}

/**
 * Tells someone why they do not get the output of a task.
 *
 * @param l    the link of who asked for it
 * @param why  the reason
 */
static void refuse_logs(const link *l, const char *why) {
    at_log_lines m = { 0, (const uint8_t *)why, (uint32_t)strlen(why) };
    at_buf       b = { 0 };
    if (at_encode_log_lines(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOG, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles a request for the output of a task: passes it on to the task's
 * worker. A manager may only ask for that of its own.
 *
 * @param l      the link of who asks
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int ask_logs(link *l, const at_frame *f, at_arena *arena) {
    at_log_request m;
    if (at_decode_log_request(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (l->role != AT_ROLE_ADMIN && strcmp(m.task.owner, at_peer_id(l->peer)) != 0) {
        return 0;
    }
    const at_cluster_task *t      = at_cluster_find_task(cluster, m.task.owner, m.task.id);
    const link            *worker = t ? find_worker(t->node->id) : NULL;
    if (!t) {
        refuse_logs(l, "there is no such task");
        return 1;
    }
    if (!worker) {
        refuse_logs(l, "its node is not connected");
        return 1;
    }

    /* The worker's answer has our nonce as its request ID. */
    at_buf b = { 0 };
    if (at_encode_log_request(&b, &m) == AT_OK) {
        snprintf(l->logs_of, sizeof l->logs_of, "%s", t->node->id);
        at_peer_send(worker->peer, AT_MSG_LOGS, l->nonce, &b);
    }
    at_buf_free(&b);
    return 1;
}

/**
 * Passes the output of a task on to whoever asked for it.
 *
 * @param node   the node that sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int pass_logs(const char *node, const at_frame *f, at_arena *arena) {
    at_log_lines m;
    at_buf       b = { 0 };
    if (at_decode_log_lines(arena, f->data, f->len, &m) != AT_OK || at_encode_log_lines(&b, &m) != AT_OK) {
        at_buf_free(&b);
        return 0;
    }
    for (link *l = links; l; l = l->next) {
        if (l->nonce == f->request_id && strcmp(l->logs_of, node) == 0) {
            l->logs_of[0] = '\0';
            at_peer_send(l->peer, AT_MSG_LOG, 0, &b);
        }
    }
    at_buf_free(&b);
    return 1;
}

/**
 * Checks whether the cluster can do without a master. One whose certificate
 * has just been blocked has been heard lately, but is not connected any more.
 *
 * @param id        its ID
 * @param removing  nonzero if it will not count as a master any more either
 * @return          NULL, also if there is no such master; or why not
 */
static const char *need_master(const char *id, int removing) {
    const at_raft_members *list   = at_replica_members(replica);
    size_t                 voters = 0, others = 0;
    int                    found = 0;
    for (size_t i = 0; i < list->n; i++) {
        const at_raft_member *m = &list->members[i];
        if (strcmp(m->id, id) == 0) {
            found = 1;
            voters += m->voter && !removing;
        } else if (m->voter) {
            voters++;
            others += strcmp(m->id, options.id) == 0 || (at_replica_heard(replica, m->id) && find_peer(AT_ROLE_MASTER, m->id));
        }
    }

    if (found && blocking) {
        return "another certificate is being blocked; try again";
    }
    if (found && others < voters / 2 + 1) {
        return "too few of the other masters can be reached";
    }
    return found && !removing && strcmp(id, options.id) == 0 ? "that is the master that leads; stop it first, so that another takes over" : NULL;
}

/**
 * Checks whether workers could still keep the blocks with one more.
 *
 * @param m  the new block, with its certificate
 * @return   nonzero if they could
 */
static int block_fits(const at_block_set *m) {
    at_arena     arena = { 0 };
    at_block_set s;
    at_cluster_block_set(cluster, &arena, &s);
    s.blocks              = at_xrealloc(s.blocks, (s.nblocks + 1) * sizeof *s.blocks);
    s.certs               = at_xrealloc(s.certs, (s.ncerts + 1) * sizeof *s.certs);
    s.blocks[s.nblocks++] = m->blocks[0];
    s.certs[s.ncerts++]   = m->certs[0];

    int fits = at_block_set_fits(&s);
    free(s.blocks);
    free(s.certs);
    at_arena_free(&arena);
    return fits;
}

/**
 * Checks the time up to which a block blocks. The admin's program worked it
 * out, and signed it: it is checked here, not changed.
 *
 * @param b    the block
 * @param who  the admin who signed it
 * @param now  our time
 * @return     NULL, or why it cannot be done
 */
static const char *check_until(const at_block *b, const at_signer *who, uint64_t now) {
    const at_stored_block *last = at_cluster_find_block(cluster, b->id);
    int                    self = strcmp(b->id, who->id) == 0; /* then it ends before the certificate in use */
    if (b->until > now + AT_CLOCK_MAX || (!self && b->until + AT_CLOCK_MAX < now)) {
        return "your clock and that of the leading master differ by more than an hour";
    }
    if (last && b->until < last->until) {
        return "it was blocked up to a later time already; is your clock behind?";
    }

    /* Whoever does it does not shut themselves out. */
    if (self && (b->until >= who->made || (last && last->until >= who->made))) {
        return "that would block the certificate that you use now; make a new one first";
    }
    if (!last && at_cluster_count_blocks(cluster) >= AT_MAX_BLOCKS) {
        return "there are too many already";
    }
    return need_master(b->id, 0);
}

/**
 * Checks a block that an admin signed: by an admin of this cluster whose
 * certificate is valid and not blocked, now, and whose clock is about ours.
 *
 * @param m    the block, with the admin's certificate
 * @param who  set to the admin
 * @return     NULL, or why it cannot be done
 */
static const char *check_new_block(const at_block_set *m, at_signer *who) {
    uint64_t now = (uint64_t)time(NULL);
    if (!at_net_tls(net)) {
        return "this cluster has no certificates";
    }
    if (m->nblocks != 1 || m->ncerts != 1 || !at_block_check(at_net_tls(net), at_net_cluster(net), &m->blocks[0], &m->certs[0], who)) {
        return "it is not signed with the key of an admin of this cluster";
    }
    if (who->expires < now || at_cluster_is_blocked(cluster, who->id, who->made)) {
        return "the certificate that signed it has expired, or is blocked";
    }

    const at_block *b = &m->blocks[0];
    if (b->at > now + AT_CLOCK_MAX || b->at + AT_CLOCK_MAX < now) {
        return "your clock and that of the leading master differ by more than an hour";
    }
    if (!block_fits(m)) {
        return "workers could not keep that many blocks";
    }
    return b->blocked ? check_until(b, who, now) : NULL;
}

/**
 * Handles an admin's wish to block certificates, or to undo that, which they
 * signed.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_block(const link *l, const at_frame *f, at_arena *arena) {
    at_block_set m;
    at_signer    who;
    if (at_decode_block_set(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const char *error = check_new_block(&m, &who);
    if (error) {
        send_outcome(l, AT_MSG_BLOCK, f->request_id, 0, error);
    } else if (!m.blocks[0].blocked && !at_cluster_is_blocked(cluster, m.blocks[0].id, 0)) {
        send_outcome(l, AT_MSG_BLOCK, f->request_id, 1, "it was not blocked"); /* or this is asked again, as the answer was lost */
    } else {
        blocking = l->nonce;
        commit(R_BLOCK, "", l->nonce, f->data, f->len);
    }
    return 1;
}

/**
 * Lists the blocked certificates for an admin.
 *
 * @param l  the admin's link
 * @param f  the message
 */
static void list_blocks(const link *l, const at_frame *f) {
    at_block_info *all  = at_xcalloc(cluster->nblocks + 1, sizeof *all);
    at_block_list  list = { all, (uint32_t)cluster->nblocks };
    at_buf         b    = { 0 };
    for (size_t i = 0; i < cluster->nblocks; i++) {
        all[i] = at_cluster_show_block(&cluster->blocks[i]);
    }
    if (at_encode_block_list(&b, &list) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_BLOCKS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(all);
}

/* ---- recovering: see docs/recovery.md ---- */

/**
 * Tells the instance of our journal, if we have one.
 *
 * @param in  set to it, to be freed
 * @return    in, or NULL if we have no journal
 */
static const at_instance *journal_instance(at_instance *in) {
    const at_raft_members *list = at_replica_members(replica);
    memset(in, 0, sizeof *in);
    if (!list->n) {
        return NULL;
    }
    at_instance_set(in, list->cluster, cluster->chain.n, 0, cluster->chain.statements);
    return in;
}

/**
 * Fills in what a census says of the workers that were heard, and of the
 * nodes in our journal that were not.
 *
 * @param m       the census
 * @param follow  the instance that a recovery would follow, or NULL
 */
static void list_heard(at_census *m, const at_instance *follow) {
    m->workers = at_xcalloc(heard.n + 1, sizeof *m->workers);
    m->missing = at_xcalloc(cluster->nnodes + 1, sizeof *m->missing);
    for (size_t i = 0; i < heard.n; i++) {
        const at_heard_worker *w  = &heard.workers[i];
        m->workers[m->nworkers++] = (at_census_worker){ w->node, w->instance.instance, w->instance.generation, w->containers, (uint8_t)at_heard_reported(w, follow) };
    }
    for (size_t i = 0; i < cluster->nnodes && m->nmissing < AT_MAX_CENSUS; i++) {
        const at_node *n = cluster->nodes[i];
        if (n->status != AT_NODE_REMOVED && !at_heard_has(&heard, n->id)) {
            m->missing[m->nmissing++] = n->id;
        }
    }
}

/**
 * Puts together the block history that a recovery would start from: from the
 * blocks that workers brought, and those in our journal.
 *
 * @param arena    owns what is decoded
 * @param out      set to the history; free it with at_block_set_free
 * @param records  set to how many valid blocks it was made of
 * @return         nonzero if it is small enough to keep
 */
static int make_history(at_arena *arena, at_block_set *out, uint32_t *records) {
    size_t        n    = heard.nblocks;
    at_block_set *sets = at_xcalloc(n + 1, sizeof *sets);
    at_heard_block_sets(&heard, arena, sets);
    at_cluster_block_set(cluster, arena, &sets[n]);

    int ok = at_block_history(at_net_tls(net), at_net_cluster(net), sets, n + 1, (uint64_t)time(NULL), out, records);
    free(sets[n].blocks);
    free(sets[n].certs);
    free(sets);
    return ok;
}

/**
 * Fills in what a census says of a cluster that no master leads: which
 * instance a recovery would follow, and from which blocks.
 *
 * @param m        the census
 * @param journal  the instance of our journal, or NULL
 * @param arena    owns what is decoded
 * @param why      set to why there is no instance to follow
 * @param size     room in why
 */
static void lost_census(at_census *m, const at_instance *journal, at_arena *arena, char *why, size_t size) {
    const at_instance *follow = at_heard_follow(&heard, journal, why, size);
    if (follow && !make_history(arena, &m->history, &m->records)) {
        snprintf(why, size, "the blocks that workers keep are too many to start from");
        follow = NULL;
    }
    m->state             = AT_CENSUS_LOST;
    m->follow            = follow ? follow->instance : 0;
    m->follow_generation = follow ? follow->generation : 0;
    list_heard(m, follow);
}

/**
 * Tells an admin what matters for a recovery: whether a master leads, and if
 * none does, which workers have reported and which instance a recovery would
 * follow.
 *
 * @param l  the admin's link
 * @param f  the message
 */
static void answer_census(const link *l, const at_frame *f) {
    at_census          m = { 0 };
    at_instance        own;
    at_arena           arena    = { 0 };
    char               why[512] = "";
    const at_instance *journal  = journal_instance(&own);
    m.journal                   = journal != NULL;
    m.instance                  = journal ? journal->instance : 0;
    m.generation                = journal ? journal->generation : 0;
    m.leader                    = at_replica_leader_address(replica);
    m.why                       = why;
    if (at_replica_leading(replica)) {
        m.state = cluster->recovering ? AT_CENSUS_RECOVERING : AT_CENSUS_LEADS;
    } else if (at_replica_has_leader(replica)) {
        m.state = AT_CENSUS_FOLLOWS;
    } else {
        lost_census(&m, journal, &arena, why, sizeof why);
    }

    at_buf b = { 0 };
    if (at_encode_census(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_CENSUS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(m.workers);
    free(m.missing);
    at_block_set_free(&m.history);
    at_arena_free(&arena);
    at_instance_free(&own);
}

/**
 * Tells where other masters reach us, after a recovery: our address, unless
 * we listen on all of them; then the one that the admin reached us at.
 *
 * @param l     the admin's link
 * @param out   set to the address
 * @param size  room in out
 */
static void own_address(const link *l, char *out, size_t size) {
    const char *a = options.address;
    if (strncmp(a, "0.0.0.0:", 8) != 0 && strncmp(a, "[::]:", 5) != 0) {
        snprintf(out, size, "%s", a);
        return;
    }
    char host[64];
    at_conn_own_addr(at_peer_conn(l->peer), host, sizeof host);
    snprintf(out, size, strchr(host, ':') ? "[%s]:%u" : "%s:%u", host, (unsigned)options.port);
}

/**
 * Checks a recovery statement: it follows the instance that the workers said,
 * our CA signed it, and it has the hash of the block history that comes with
 * it. That history is the one the admin was shown: it is taken as it is, also
 * if more workers reported since.
 *
 * @param r       the statement, with its history
 * @param follow  the instance to follow
 * @param chain   set to the new instance's chain, to be freed
 * @return        NULL, or why it is refused
 */
static const char *check_statement(const at_recover *r, const at_instance *follow, at_chain *chain) {
    const at_recovery *m = &r->statement;
    uint8_t            hash[AT_HASH];
    chain->n          = follow->nchain + 1;
    chain->statements = at_xcalloc(chain->n, sizeof *chain->statements);
    memcpy(chain->statements, follow->chain, follow->nchain * sizeof *chain->statements);
    chain->statements[follow->nchain] = *m;

    if (m->generation != follow->generation + 1 || m->previous != follow->instance) {
        return "the statement does not follow the instance that the workers belong to now; run atlas recover again";
    }
    if (!at_chain_valid(at_net_tls(net), at_net_cluster(net), m->instance, m->generation, chain->statements, chain->n)) {
        return "the statement is not signed by this cluster's CA, or is not of this cluster";
    }
    if (!at_block_set_fits(&r->history) || !at_block_set_hash(&r->history, hash) || memcmp(m->blocks, hash, AT_HASH) != 0) {
        return "the statement does not have the hash of the block history that came with it";
    }
    return NULL;
}

/**
 * Becomes the only master of a new instance of the cluster, whose first record
 * is RECOVERY, with its chain.
 *
 * @param l      the admin's link
 * @param rec    the statement, with its block history
 * @param chain  the new instance's chain
 */
static void start_instance(const link *l, const at_recover *rec, const at_chain *chain) {
    const at_recovery *m = &rec->statement;
    char               address[AT_ADDR_MAX + 1];
    at_recovered       first = { *chain, rec->history };
    at_buf             b     = { 0 };
    if (at_encode_recovered(&b, &first) != AT_OK || b.len > AT_MAX_RECORD) {
        send_outcome(l, AT_MSG_RECOVER, 0, 0, "the chain and the block history are too long");
        at_buf_free(&b);
        return;
    }

    own_address(l, address, sizeof address);
    at_log("recovering cluster %s as instance %016llx, generation %llu, which follows %016llx; other masters reach this one at %s", m->cluster,
           (unsigned long long)m->instance, (unsigned long long)m->generation, (unsigned long long)m->previous, address);
    at_record r = { R_RECOVERY, AT_STATE_VERSION, "", b.data, b.len };
    recovering  = l->nonce;
    at_replica_recover(replica, m->instance, address, &r);
    at_heard_clear(&heard);
    at_buf_free(&b);
}

/**
 * Starts a new instance of the cluster, as an admin says with a statement that
 * the CA signed: we are its only master, and its first record is RECOVERY. The
 * admin is told once that is committed.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int recover(const link *l, const at_frame *f, at_arena *arena) {
    at_recover         m;
    at_instance        own;
    at_chain           chain    = { 0 };
    char               why[512] = "";
    const char        *error    = NULL;
    const at_instance *follow   = NULL;
    if (at_decode_recover(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    if (at_replica_has_leader(replica)) {
        error = "a master leads the cluster: it is not lost";
    } else if ((follow = at_heard_follow(&heard, journal_instance(&own), why, sizeof why)) == NULL) {
        error = why;
    } else {
        error = check_statement(&m, follow, &chain);
    }
    if (error) {
        send_outcome(l, AT_MSG_RECOVER, f->request_id, 0, error);
    } else {
        start_instance(l, &m, &chain);
    }
    free(chain.statements);
    at_instance_free(&own);
    return 1;
}

/**
 * Handles an admin's word that the recovery is done: claims may be made again.
 *
 * @param l  the admin's link
 * @param f  the message
 */
static void end_recovery(const link *l, const at_frame *f) {
    if (!cluster->recovering) {
        send_outcome(l, AT_MSG_RECOVERED, f->request_id, 1, "");
        return;
    }
    commit(R_RECOVERED, "", l->nonce, NULL, 0);
}

/**
 * Handles an admin's message about the masters or anything else
 * that only an admin asks.
 *
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int from_admin(link *l, const at_frame *f, at_arena *arena) {
    if (f->type == AT_MSG_MASTERS) {
        at_buf b = { 0 };
        if (at_replica_list(replica, &b)) {
            at_peer_send(l->peer, AT_MSG_MASTERS, f->request_id, &b);
        }
        at_buf_free(&b);
        return 1;
    }

    if (f->type == AT_MSG_DOCUMENT_GET) {
        return about_document(l, f, arena);
    }
    if (f->type == AT_MSG_SECRET_SET) {
        return set_secret(l, f, arena);
    }
    if (f->type == AT_MSG_MANAGER) {
        return about_manager(l, f, arena);
    }
    if (f->type == AT_MSG_BLOCK) {
        return got_block(l, f, arena);
    }
    if (f->type == AT_MSG_BLOCKS) {
        list_blocks(l, f);
        return 1;
    }
    if (f->type == AT_MSG_MANAGERS) {
        list_managers(l, f);
        return 1;
    }
    if (f->type == AT_MSG_MANAGER_REMOVE) {
        return remove_manager(l, f, arena);
    }
    if (f->type == AT_MSG_NODE_REMOVE) {
        return remove_node(l, f, arena);
    }
    if (f->type == AT_MSG_NODE_CONTAINERS) {
        return list_containers(l, f, arena);
    }
    if (f->type == AT_MSG_NODE_TRUST) {
        return trust_node(l, f, arena);
    }
    if (f->type == AT_MSG_LOGIN_SET) {
        return set_login(l, f, arena);
    }
    if (f->type == AT_MSG_CENSUS) {
        answer_census(l, f);
        return 1;
    }
    if (f->type == AT_MSG_RECOVER) {
        return recover(l, f, arena);
    }
    if (f->type == AT_MSG_RECOVERED) {
        end_recovery(l, f);
        return 1;
    }

    at_document m;
    if (f->type != AT_MSG_MASTER_REMOVE || l->change || at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    l->request        = f->request_id;
    const char *error = need_master(m.name, 1);
    if (!error) {
        error = at_replica_remove(replica, m.name, &l->change);
    }
    if (error) {
        answer_change(l, error);
    } else {
        at_log("removing master %s", m.name);
    }
    return 1;
}

/* ---- peers ---- */

/**
 * Answers a master that asks to join the cluster: see docs/setup.md. One that
 * we do not take in is told why, and asks no more.
 *
 * @param p  the master
 * @param f  its JOIN
 */
static void consider_join(at_peer *p, const at_frame *f) {
    at_arena arena = { 0 };
    at_join  m;
    if (at_decode_join(&arena, f->data, f->len, &m) != AT_OK) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
    } else if (!at_replica_leading(replica)) {
        send_to_leader(p);
    } else {
        char from[64], why[256];
        at_peer_address(p, from, sizeof from);
        if (at_replica_join(replica, at_peer_id(p), &m, from, why, sizeof why)) {
            at_log("refusing master %s, which asks to join: %s", at_peer_id(p), why);
            at_peer_reject(p, AT_REJECT_DENIED, NULL, why);
        }
    }
    at_arena_free(&arena);
}

/**
 * Called when a peer introduces itself.
 *
 * @param p      the peer
 * @param epoch  the epoch it holds, or 0
 * @param ctx    not used
 */
static void on_hello(at_peer *p, uint64_t epoch, void *ctx) {
    (void)ctx;
    link *l  = at_xcalloc(1, sizeof *l);
    l->peer  = p;
    l->role  = at_peer_role(p);
    l->nonce = ++last_nonce;
    l->next  = links;
    links    = l;
    at_peer_set_data(p, l);

    const char *id = at_peer_id(p);
    if (is_blocked(at_peer_conn(p), NULL)) {
        refuse_blocked(l);
    } else if (l->role == AT_ROLE_MASTER && at_peer_program(p)->state < cluster->version) {
        at_peer_reject(p, AT_REJECT_VERSION, NULL, "that master cannot read what the others save");
    } else if (l->role == AT_ROLE_MASTER) {
        at_peer_accept(p, 1);
        if (at_replica_leading(replica)) {
            send_key(l);
        }
    } else if (!at_replica_leading(replica) && l->role == AT_ROLE_ADMIN && at_peer_recover(p)) {
        at_peer_accept(p, 1); /* to recover the cluster, if it is lost */
    } else if (!at_replica_leading(replica)) {
        if (l->role == AT_ROLE_WORKER) {
            listen_to(p);
        }
        send_to_leader(p);
    } else if (l->role == AT_ROLE_ADMIN) {
        at_peer_accept(p, 1);
    } else if (l->role == AT_ROLE_MANAGER && (strcmp(id, AT_ADMIN_OWNER) == 0 || is_reserved(id))) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "this manager ID is reserved");
    } else if (epoch && at_fence_current(cluster->fence, l->role, id, epoch)) {
        at_peer_accept(p, epoch); /* a reconnect changes nothing */
        send_block_set(l);
    } else if (!epoch && at_peer_standby(p) && find_peer(l->role, id)) {
        char where[64];
        at_peer_address(find_peer(l->role, id)->peer, where, sizeof where);
        at_peer_reject(p, AT_REJECT_BUSY, where, "another instance is connected");
    } else {
        uint8_t data[9];
        data[0] = (uint8_t)l->role;
        memcpy(data + 1, &l->nonce, sizeof l->nonce);
        commit(R_ADMIT, id, epoch, data, sizeof data);
    }
}

/**
 * Called when a peer has disconnected.
 *
 * @param p       the peer
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_close(at_peer *p, int reason, void *ctx) {
    (void)ctx;
    link  *l  = at_peer_data(p);
    link **at = &links;
    while (*at != l) {
        at = &(*at)->next;
    }
    *at = l->next;
    at_rollout_closed(p);
    /* Unless it already reconnected, or we are the ones shutting down. */
    if (l->reported && !stopping && !find_worker(at_peer_id(p))) {
        at_log("worker %s disconnected (%s)", at_peer_id(p), at_close_reason_name(reason));
        commit(R_NODE_DOWN, at_peer_id(p), 0, NULL, 0);
    }
    if (l->role == AT_ROLE_WORKER) {
        stop_login_checks(at_peer_id(p));
    }
    forget_records(l);
    at_buf_free(&l->login);
    free(l);
}

/**
 * Handles a message from a worker. It is decoded here as well as when it is
 * applied, so that only valid messages are recorded.
 *
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int from_worker(link *l, const at_frame *f, at_arena *arena) {
    const char *id = at_peer_id(l->peer);
    if (f->type == AT_MSG_NODE_REPORT) {
        at_node_report m;
        if (f->len > AT_MAX_RECORD || at_decode_node_report(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        if (!must_wait(l, &m) && !hold(l, f, &m)) {
            l->reported = 1;
            forget_records(l);
            commit(R_NODE_UP, id, 0, f->data, f->len);
        }
        return 1;
    }
    if (f->type == AT_MSG_TASK_RECORD && l->asked) {
        return got_record(l, f, arena);
    }
    if (f->type == AT_MSG_BLOCK_SET) {
        take_late_blocks(l, f);
        return 1;
    }
    if (f->type == AT_MSG_TASK_STATUS && l->asked && !l->reported) {
        return 1; /* its next report tells */
    }
    if (f->type == AT_MSG_TASK_STATUS && l->reported) {
        at_task_status m;
        if (at_decode_task_status(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        commit(R_TASK_STATUS, id, 0, f->data, f->len);
        return 1;
    }
    if (f->type == AT_MSG_LOG) {
        return pass_logs(id, f, arena);
    }
    if (f->type == AT_MSG_LOGIN_GET) {
        return give_login(l, f, arena);
    }
    if (f->type == AT_MSG_LOGIN_CHECKED) {
        return login_checked(id, f, arena);
    }
    return 0;
}

/**
 * Handles a claim.
 *
 * @param l      the link of who makes it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_claim(const link *l, const at_frame *f, at_arena *arena) {
    at_claim m;
    if (f->len > AT_MAX_RECORD || at_decode_claim(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (l->role == AT_ROLE_ADMIN) {
        commit(R_CLAIM, AT_ADMIN_OWNER, 0, f->data, f->len);
    } else {
        commit(R_CLAIM, at_peer_id(l->peer), at_peer_epoch(l->peer), f->data, f->len);
    }
    return 1;
}

/**
 * Handles the wish to stop a task, or the news that its end was seen. A
 * manager may only send that about its own; an admin has seen nothing.
 *
 * @param l      the link of who sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int about_task(const link *l, const at_frame *f, at_arena *arena) {
    at_task_ref m;
    int         admin = l->role == AT_ROLE_ADMIN, seen = f->type == AT_MSG_TASK_SEEN;
    if (at_decode_task_ref(arena, f->data, f->len, &m) != AT_OK || (admin && seen)) {
        return 0;
    }
    if (!admin && strcmp(m.owner, at_peer_id(l->peer)) != 0) {
        return 0;
    }

    /* It is said of every task that has ended, also if nobody asked. */
    const at_cluster_task *t = at_cluster_find_task(cluster, m.owner, m.id);
    if (seen && t && t->unseen) {
        commit(R_TASK_SEEN, "", at_peer_epoch(l->peer), f->data, f->len);
    } else if (!seen) {
        commit(R_TASK_STOP, "", admin ? 0 : at_peer_epoch(l->peer), f->data, f->len);
    }
    return 1;
}

/**
 * Handles a message from a manager or an admin.
 *
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int from_manager(link *l, const at_frame *f, at_arena *arena) {
    int admin = l->role == AT_ROLE_ADMIN;
    if (f->type == AT_MSG_WATCH) {
        l->watching = 1;
        if (!admin) {
            send_own_document(l);
            send_secret(l);
        }
        send_snapshot(l->peer);
        return 1;
    }
    if (f->type == AT_MSG_CLAIM) {
        return got_claim(l, f, arena);
    }
    if (f->type == AT_MSG_TASK_STOP || f->type == AT_MSG_TASK_SEEN) {
        return about_task(l, f, arena);
    }
    if (f->type == AT_MSG_DOCUMENT_SET) {
        return about_document(l, f, arena);
    }
    if (f->type == AT_MSG_LOGS) {
        return ask_logs(l, f, arena);
    }
    return admin && from_admin(l, f, arena);
}

/**
 * Handles a message from a peer.
 *
 * @param p    the peer
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_peer *p, const at_frame *f, void *ctx) {
    (void)ctx;
    link    *l     = at_peer_data(p);
    at_arena arena = { 0 };
    if (stopping) {
        return;
    }
    if (l->role == AT_ROLE_MASTER) {
        if (f->type == AT_MSG_RAFT) {
            at_replica_receive(replica, at_peer_id(p), f);
        } else if (f->type == AT_MSG_JOIN) {
            consider_join(p, f);
        } else {
            at_rollout_message(p, f);
        }
        return;
    }
    /* An admin that came to recover the cluster may only do that until we
     * lead. */
    if (!at_replica_leading(replica) && f->type != AT_MSG_CENSUS && f->type != AT_MSG_RECOVER) {
        send_to_leader(p);
        return;
    }
    int ok = at_rollout_message(p, f);
    if (ok < 0) {
        ok = l->role == AT_ROLE_WORKER ? from_worker(l, f, &arena) : from_manager(l, f, &arena);
    }
    if (!ok) {
        at_log("unacceptable message 0x%04x from %s", f->type, at_peer_id(p));
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
    }
    at_arena_free(&arena);
}

/* ---- main ---- */

/**
 * Declares nodes lost that have been disconnected for too long.
 *
 * @param now  the time
 */
static void find_lost(uint64_t now) {
    for (size_t i = 0; i < cluster->nnodes; i++) {
        at_node *n = cluster->nodes[i];
        if (n->status != AT_NODE_DOWN || now - n->down_since < lost_ms) {
            continue;
        }
        n->down_since = now; /* ask once */
        at_log("node %s is lost", n->id);
        commit(R_NODE_LOST, n->id, 0, NULL, 0);
    }
}

/**
 * Called every second.
 *
 * @param timer  the timer
 */
static void on_second(uv_timer_t *timer) {
    int leading = at_replica_leading(replica);
    if (leading || at_replica_leader_address(replica)) {
        at_keeper_ready();
    }
    if (leading) {
        find_lost(uv_now(timer->loop));
        raise_version(uv_now(timer->loop));
    }
    at_rollout_tick(leading);
}

/**
 * Stops the master.
 *
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    stopping = 1;
    at_net_stop(net);
}

#define HELP "atlas master --help"

static const char *const option_names[] = { "--name", "--listen", "--address", "--master", "--tls", "--journal", "--lost-after", "--compact", NULL };

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas master [FOLDER] [options]\n"
           "       atlas master --create-config NAME [--new-cluster] [--address ADDR]\n"
           "The first starts a master, with the settings in FOLDER. The second makes such a folder\n"
           "of the current cluster (see atlas connect), to copy to a server.\n"
           "\n"
           "  --new-cluster       start a new cluster, if there is no journal yet; without this\n"
           "                      it asks the masters to let it join theirs\n"
           "  --master ADDR       where those are; repeatable\n"
           "  --name ID           this master's ID, as in its certificate; default m1\n"
           "  --listen ADDR       default 127.0.0.1:7400\n"
           "  --address ADDR      where others reach it, if that is different\n"
           "  --tls DIR           certificates; default $ATLAS_TLS\n"
           "  --journal FILE      default atlas.journal\n"
           "  --lost-after SECS   declare a disconnected node lost; default 60\n");
    exit(0);
}

/**
 * Handles an option that has a value.
 *
 * @param name   the option
 * @param value  its value
 * @return       nonzero if it is valid
 */
static int set_option(const char *name, const char *value) {
    if (strcmp(name, "--name") == 0 && at_id_valid(value)) {
        options.id = value;
    } else if (strcmp(name, "--listen") == 0 && strlen(value) <= AT_ADDR_MAX) {
        listen_addr = value;
    } else if (strcmp(name, "--address") == 0 && strlen(value) <= AT_ADDR_MAX) {
        options.address = options.join_address = value;
    } else if (strcmp(name, "--master") == 0 && at_addr_valid(value) && nmasters < AT_MAX_MASTERS) {
        masters[nmasters++] = value;
    } else if (strcmp(name, "--tls") == 0) {
        tls_dir = value;
    } else if (strcmp(name, "--journal") == 0) {
        options.path = value;
    } else if (strcmp(name, "--lost-after") == 0 && atoi(value) > 0) {
        lost_ms = (uint64_t)atoi(value) * 1000;
    } else if (strcmp(name, "--compact") == 0 && at_parse_memory(value)) {
        options.compact_size = (size_t)at_parse_memory(value);
    } else {
        return 0;
    }
    return 1;
}

/**
 * Reads the arguments.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 */
static void parse_args(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            usage();
        }
        if (strcmp(argv[i], "--new-cluster") == 0) {
            options.new_cluster = 1;
        } else if (i + 1 < argc && set_option(argv[i], argv[i + 1])) {
            i++;
        } else {
            at_bad_option(HELP, option_names, argv[i], argv[i + 1]);
        }
    }
}

/**
 * Checks the addresses.
 */
static void check_addresses(void) {
    if (!at_addr_allowed(net, listen_addr)) {
        at_die("cannot listen on %s: it is not valid, or it is not on this machine only, which takes --tls", listen_addr);
    }
    if (!options.address) {
        options.address = listen_addr;
    }
    options.port = (uint16_t)atoi(strrchr(listen_addr, ':') + 1);
    if (!at_addr_allowed(net, options.address)) {
        at_die("%s is not a valid address", options.address);
    }

    /* Everyone would be sent to their own machine. */
    if (options.new_cluster && (strncmp(options.address, "0.0.0.0:", 8) == 0 || strncmp(options.address, "[::]:", 5) == 0)) {
        at_die("with --new-cluster and --listen %s, give the address where others can reach this master: --address ADDR", listen_addr);
    }
}

/**
 * Reads which cluster we belonged to, if we keep that: a master that has lost
 * its journal must not start another one. Exits if the file is not valid.
 */
static void load_instance(void) {
    char why[512];
    instance_file = at_config_instance_file("master");
    if (instance_file && !at_instance_load(&kept, instance_file, why, sizeof why)) {
        at_die("%s", why);
    }
    options.instance = kept.instance;

    /* Ask the masters that we were given, and those that we last heard of. */
    for (uint32_t i = 0; i < kept.nmasters && nmasters < sizeof masters / sizeof *masters; i++) {
        masters[nmasters++] = kept.masters[i];
    }
    options.masters  = masters;
    options.nmasters = nmasters;
}

/**
 * Runs until told to stop.
 */
static void run(void) {
    uv_loop_t *loop = at_net_loop(net);
    /* Closing them ends after this has returned. */
    static uv_timer_t  seconds;
    static uv_signal_t sigint, sigterm;
    uv_timer_init(loop, &seconds);
    uv_timer_start(&seconds, on_second, 1000, 1000);
    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    at_log("master %s of cluster %s listening on %s", options.id, at_net_cluster(net), listen_addr);
    at_net_run(net);
    at_log("stopping");

    uv_close((uv_handle_t *)&seconds, NULL);
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);
}

/**
 * Runs the master.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_master_main(int argc, char **argv) {
    static const at_server_handlers  handlers = { on_hello, on_message, on_close };
    static const at_replica_handlers changes  = { on_commit, on_check, on_save, on_restore, on_lead, on_masters, send_to_master, on_master_message, on_version, is_blocked };
    parse_args(argc, argv);
    net        = at_open_net(tls_dir);
    last_nonce = at_random64(); /* other masters see our nonces too */
    check_addresses();
    create_cluster();
    at_logins_start(options.path);

    /* Listening comes first: it keeps a second master off the same journal. No
     * connection is handled until the loop runs. */
    server = at_server_start(net, listen_addr, &handlers, NULL);
    if (!server) {
        at_die("cannot listen on %s", listen_addr);
    }
    load_instance();
    replica = at_replica_start(net, &options, &changes, NULL);
    tell_masters();
    at_rollout_start(&(at_rollout_host){ net, list_servers, get_version, restart });
    run();

    at_rollout_stop();
    at_replica_stop(replica);
    at_net_destroy(net);
    at_server_free(server);
    at_replica_free(replica);
    at_cluster_free(cluster);
    at_instance_free(&kept);
    at_logins_stop();
    return at_install_status(0);
}
