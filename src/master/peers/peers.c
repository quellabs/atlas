#include "master/peers/peers.h"

#include "core/util.h"
#include "master/master.h"
#include "master/members/members.h"
#include "master/peers/managers.h"
#include "master/peers/workers.h"
#include "master/recovery/joining.h"
#include "master/recovery/recover.h"
#include "master/security/blocks.h"
#include "master/security/credentials.h"
#include "upgrade/rollout.h"

#include <stdlib.h>
#include <string.h>

static at_link *links;
static uint64_t last_nonce;

/**
 * Starts numbering peers. Other masters see our nonces too, in the records
 * that we commit, so they start at random.
 */
void at_peers_start(void) {
    last_nonce = at_random64();
}

/**
 * Tells the first connected peer; the others follow by their next.
 * @return  its link, or NULL
 */
at_link *at_peers_first(void) {
    return links;
}

/**
 * Checks whether a peer has been accepted, and is not being shut out.
 * @param l  the peer's link
 * @return   nonzero if it has
 */
int at_peers_accepted(const at_link *l) {
    return at_peer_epoch(l->peer) != 0 && !l->blocked;
}

/**
 * Finds a connected peer.
 * @param role  its role
 * @param id    its ID
 * @return      its link, or NULL
 */
at_link *at_peers_find(int role, const char *id) {
    for (at_link *l = links; l; l = l->next) {
        if (l->role == role && at_peers_accepted(l) && strcmp(at_peer_id(l->peer), id) == 0) {
            return l;
        }
    }
    return NULL;
}

/**
 * Finds the connected worker of a node.
 * @param node  the node's ID
 * @return      its link, or NULL
 */
at_link *at_peers_worker(const char *node) {
    return at_peers_find(AT_ROLE_WORKER, node);
}

/**
 * Finds the peer that asked for something, by the nonce that the record of it
 * carries. Records that nobody here asked for carry another master's nonce,
 * or 0.
 * @param nonce  the nonce
 * @return       its link, or NULL
 */
at_link *at_peers_asked(uint64_t nonce) {
    if (!nonce) {
        return NULL;
    }
    for (at_link *l = links; l; l = l->next) {
        if (l->nonce == nonce) {
            return l;
        }
    }
    return NULL;
}

/**
 * Checks whether the certificate at the other end of a connection has been
 * blocked.
 * @param c    the connection, or NULL
 * @param ctx  not used
 * @return     nonzero if it has
 */
int at_peers_is_blocked(const at_conn *c, void *ctx) {
    (void)ctx;
    const char *id = c ? at_conn_peer_id(c) : NULL;
    return id && at_cluster_is_blocked(at_master_cluster(), id, at_conn_peer_made(c));
}

/**
 * Disconnects a peer whose certificate has been blocked.
 * @param l  its link
 */
static void refuse_blocked(at_link *l) {
    at_log("refused %s: its certificate has been blocked", at_conn_peer_id(at_peer_conn(l->peer)));
    l->blocked = 1;
    at_peer_reject(l->peer, AT_REJECT_DENIED, NULL, "this certificate has been blocked");
}

/**
 * Disconnects everyone whose certificate has been blocked, other masters too.
 * @return  how many had connected to us
 */
size_t at_peers_disconnect_blocked(void) {
    size_t n = 0;
    for (at_link *l = links; l; l = l->next) {
        if (l->blocked || !at_peers_is_blocked(at_peer_conn(l->peer), NULL)) {
            continue;
        }
        refuse_blocked(l);
        n++;
    }

    if (at_master_replica()) {
        at_replica_check_links(at_master_replica());
    }
    return n;
}

/**
 * Tells an admin, or a manager, how something went.
 * @param l        the link
 * @param type     the message type
 * @param request  what they called it
 * @param ok       whether it went well
 * @param message  why not, or what else there is to say
 */
void at_peers_outcome(const at_link *l, uint16_t type, uint64_t request, int ok, const char *message) {
    at_master_result m = { ok != 0, message };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, type, request, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells whoever asked for something how it went, once its record has been
 * applied, if they are connected to us.
 * @param nonce    the nonce that the record carries
 * @param type     the message type
 * @param ok       whether it went well
 * @param message  why not, or what else there is to say
 */
void at_peers_tell_asker(uint64_t nonce, uint16_t type, int ok, const char *message) {
    const at_link *l = at_peers_asked(nonce);
    if (l) {
        at_peers_outcome(l, type, 0, ok, message);
    }
}

/**
 * Sends a peer to the leader.
 * @param p  the peer
 */
void at_peers_to_leader(at_peer *p) {
    at_peer_reject(p, AT_REJECT_NOT_LEADER, at_replica_leader_address(at_master_replica()), "this master is not the leader");
}

/**
 * Adds a link for a peer that has just introduced itself.
 * @param p  the peer
 * @return   its link
 */
static at_link *add_link(at_peer *p) {
    at_link *l = at_xcalloc(1, sizeof *l);
    l->peer    = p;
    l->role    = at_peer_role(p);
    l->nonce   = ++last_nonce;
    l->next    = links;
    links      = l;
    at_peer_set_data(p, l);
    return l;
}

/**
 * Lets another master in, unless it cannot read what we save.
 * @param l  its link
 */
static void hello_master(at_link *l) {
    if (at_peer_program(l->peer)->state < at_master_cluster()->version) {
        at_peer_reject(l->peer, AT_REJECT_VERSION, NULL, "that master cannot read what the others save");
        return;
    }
    at_peer_accept(l->peer, 1);
    if (at_master_leading()) {
        at_credentials_send_key(l);
    }
}

/**
 * Handles a worker, manager or admin that introduces itself to a master that
 * does not lead: only an admin that comes to recover the cluster stays. A
 * worker is heard first, in case the cluster has to be recovered.
 * @param l  its link
 */
static void hello_follower(at_link *l) {
    if (l->role == AT_ROLE_ADMIN && at_peer_recover(l->peer)) {
        at_peer_accept(l->peer, 1);
        return;
    }
    if (l->role == AT_ROLE_WORKER) {
        at_recover_listen(l->peer);
    }
    at_peers_to_leader(l->peer);
}

/**
 * Lets a worker or manager in once the masters agree on its epoch: a newer one
 * fences the one before. One that reconnects with the epoch it has changes
 * nothing; one that would replace a connected one, but only stands by, is told
 * where that one is.
 * @param l      its link
 * @param epoch  the epoch it holds, or 0
 */
static void hello_fenced(at_link *l, uint64_t epoch) {
    const char *id = at_peer_id(l->peer);
    if (epoch && at_fence_current(at_master_cluster()->fence, l->role, id, epoch)) {
        at_peer_accept(l->peer, epoch);
        at_blocks_send(l);
        return;
    }

    const at_link *there = at_peers_find(l->role, id);
    if (!epoch && at_peer_standby(l->peer) && there) {
        char where[64];
        at_peer_address(there->peer, where, sizeof where);
        at_peer_reject(l->peer, AT_REJECT_BUSY, where, "another instance is connected");
        return;
    }

    /* R_ADMIT carries the role and our nonce, so that we find the link again. */
    uint8_t data[9];
    data[0] = (uint8_t)l->role;
    memcpy(data + 1, &l->nonce, sizeof l->nonce);
    at_master_commit(R_ADMIT, id, epoch, data, sizeof data);
}

/**
 * Called when a peer introduces itself.
 * @param p      the peer
 * @param epoch  the epoch it holds, or 0
 * @param ctx    not used
 */
void at_peers_hello(at_peer *p, uint64_t epoch, void *ctx) {
    (void)ctx;
    at_link    *l  = add_link(p);
    const char *id = at_peer_id(p);
    if (at_peers_is_blocked(at_peer_conn(p), NULL)) {
        refuse_blocked(l);
        return;
    }

    /* Only a leader lets workers, managers and admins in. */
    if (l->role == AT_ROLE_MASTER) {
        hello_master(l);
        return;
    }
    if (!at_master_leading()) {
        hello_follower(l);
        return;
    }

    if (l->role == AT_ROLE_ADMIN) {
        at_peer_accept(p, 1);
        return;
    }
    if (l->role == AT_ROLE_MANAGER && (strcmp(id, AT_ADMIN_OWNER) == 0 || at_managers_is_reserved(id))) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "this manager ID is reserved");
        return;
    }
    hello_fenced(l, epoch);
}

/**
 * Handles a message from a peer: hands it to the module for its role.
 * @param p    the peer
 * @param f    the message
 * @param ctx  not used
 */
void at_peers_message(at_peer *p, const at_frame *f, void *ctx) {
    (void)ctx;
    at_link *l = at_peer_data(p);
    if (at_master_stopping()) {
        return;
    }
    if (l->role == AT_ROLE_MASTER) {
        at_members_message(p, f);
        return;
    }

    /* An admin that came to recover the cluster may only do that until we
     * lead. */
    if (!at_master_leading() && f->type != AT_MSG_CENSUS && f->type != AT_MSG_RECOVER) {
        at_peers_to_leader(p);
        return;
    }

    /* Upgrades come first; what is left is for the role. */
    at_arena arena = { 0 };
    int      ok    = at_rollout_message(p, f);
    if (ok < 0) {
        ok = l->role == AT_ROLE_WORKER ? at_workers_message(l, f, &arena) : at_managers_message(l, f, &arena);
    }
    if (!ok) {
        at_log("unacceptable message 0x%04x from %s", f->type, at_peer_id(p));
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
    }
    at_arena_free(&arena);
}

/**
 * Called when a peer has disconnected.
 * @param p       the peer
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
// cppcheck-suppress constParameterPointer ; it is an at_server_handlers callback
void at_peers_closed(at_peer *p, int reason, void *ctx) {
    (void)ctx;
    at_link  *l  = at_peer_data(p);
    at_link **at = &links;
    while (*at != l) {
        at = &(*at)->next;
    }
    *at = l->next;
    at_rollout_closed(p);

    /* Its node is down, unless it already reconnected, or we are the ones
     * shutting down. */
    if (l->worker.reported && !at_master_stopping() && !at_peers_worker(at_peer_id(p))) {
        at_log("worker %s disconnected (%s)", at_peer_id(p), at_close_reason_name(reason));
        at_master_commit(R_NODE_DOWN, at_peer_id(p), 0, NULL, 0);
    }
    if (l->role == AT_ROLE_WORKER) {
        at_credentials_worker_gone(at_peer_id(p));
    }

    at_joining_forget(l);
    at_buf_free(&l->admin.login);
    free(l);
}
