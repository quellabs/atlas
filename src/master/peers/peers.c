#include "master/peers/peers.h"

#include "core/util.h"
#include "master/api/api.h"
#include "master/master.h"
#include "master/members/members.h"
#include "master/peers/managers.h"
#include "master/peers/watch.h"
#include "master/peers/workers.h"
#include "master/recovery/joining.h"
#include "master/recovery/recover.h"
#include "master/security/blocks.h"
#include "master/security/credentials.h"
#include "upgrade/rollout.h"

#include <stdio.h>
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
 * Gives out a nonce that no link has: for who asks without one, such as the
 * admins' page for the output of a task.
 * @return  the nonce
 */
uint64_t at_peers_nonce(void) {
    return ++last_nonce;
}

/* ---- links, whatever they use ---- */

/**
 * Tells a peer's ID: what its certificate says, or without TLS what it said.
 * @param l  its link
 * @return   the ID
 */
const char *at_link_id(const at_link *l) {
    return l->peer ? at_peer_id(l->peer) : l->api.id;
}

/**
 * Tells the epoch that a peer was let in with.
 * @param l  its link
 * @return   the epoch, or 0 if it has not been let in
 */
uint64_t at_link_epoch(const at_link *l) {
    return l->peer ? at_peer_epoch(l->peer) : l->api.epoch;
}

/**
 * Tells where a peer connects from.
 * @param l     its link
 * @param out   set to the address, without a port
 * @param size  room in out
 */
void at_link_address(const at_link *l, char *out, size_t size) {
    if (l->peer) {
        at_peer_address(l->peer, out, size);
        return;
    }
    at_api_address(l, out, size);
}

/**
 * Sends a peer a message. A manager that uses the HTTP API gets what it needs
 * of it, as an event.
 * @param l        its link
 * @param type     the message type
 * @param request  the request ID
 * @param b        the message
 */
void at_link_send(const at_link *l, uint16_t type, uint64_t request, const at_buf *b) {
    if (l->peer) {
        at_peer_send(l->peer, type, request, b);
        return;
    }
    at_api_send(l, type, request, b);
}

/**
 * Refuses a peer, or sends it away: it is disconnected.
 * @param l        its link
 * @param code     why, an AT_REJECT_*
 * @param where    for AT_REJECT_NOT_LEADER the leader's address, for
 *                 AT_REJECT_BUSY that of the other instance; or NULL
 * @param message  for people
 */
void at_link_reject(at_link *l, int code, const char *where, const char *message) {
    if (l->peer) {
        at_peer_reject(l->peer, code, where, message);
        return;
    }
    at_api_reject(l, code, where, message);
}

/* ---- the list ---- */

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
    return at_link_epoch(l) != 0 && !l->blocked && !l->api.gone;
}

/**
 * Finds a connected peer.
 * @param role  its role
 * @param id    its ID
 * @return      its link, or NULL
 */
at_link *at_peers_find(int role, const char *id) {
    for (at_link *l = links; l; l = l->next) {
        if (l->role == role && at_peers_accepted(l) && strcmp(at_link_id(l), id) == 0) {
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
 * Checks whether a peer's certificate has been blocked.
 * @param l  its link
 * @return   nonzero if it has
 */
static int link_blocked(const at_link *l) {
    if (l->peer) {
        return at_peers_is_blocked(at_peer_conn(l->peer), NULL);
    }
    return l->api.made && at_cluster_is_blocked(at_master_cluster(), l->api.id, l->api.made);
}

/**
 * Disconnects a peer whose certificate has been blocked.
 * @param l  its link
 */
static void refuse_blocked(at_link *l) {
    at_log("refused %s: its certificate has been blocked", at_link_id(l));
    l->blocked = 1;
    at_link_reject(l, AT_REJECT_DENIED, NULL, "this certificate has been blocked");
}

/**
 * Disconnects everyone whose certificate has been blocked, other masters too.
 * @return  how many had connected to us
 */
size_t at_peers_disconnect_blocked(void) {
    size_t n = 0;
    for (at_link *l = links; l; l = l->next) {
        if (l->blocked || !link_blocked(l)) {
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
        at_link_send(l, type, request, &b);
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
 * Sends a peer to the leader. One that uses the HTTP API is sent to the
 * leader's API address, which the API finds itself.
 * @param l  its link
 */
void at_peers_to_leader(at_link *l) {
    at_link_reject(l, AT_REJECT_NOT_LEADER, at_replica_leader_address(at_master_replica()), "this master is not the leader");
}

/**
 * Adds a link.
 * @param p     the peer, or NULL for a manager that uses the HTTP API
 * @param role  its role
 * @return      its link
 */
static at_link *add_link(at_peer *p, int role) {
    at_link *l = at_xcalloc(1, sizeof *l);
    l->peer    = p;
    l->role    = role;
    l->nonce   = ++last_nonce;
    l->next    = links;
    links      = l;

    if (p) {
        at_peer_set_data(p, l);
    }
    return l;
}

/**
 * Takes a link out of the list, so that it is not found any more.
 * @param l  the link
 */
static void unlink_link(at_link *l) {
    at_link **at = &links;
    while (*at != l) {
        at = &(*at)->next;
    }
    *at = l->next;
}

/**
 * Tells watchers that a manager has disconnected, once its link is out of the
 * list: another instance of it may still be connected. One that was never let
 * in had not connected.
 * @param l  the link
 */
static void manager_gone(const at_link *l) {
    if (l->role != AT_ROLE_MANAGER || !at_link_epoch(l) || at_master_stopping()) {
        return;
    }
    at_watch_manager(at_link_id(l));
}

/**
 * Frees a link, once it is out of the list.
 * @param l  the link
 */
static void free_link(at_link *l) {
    at_joining_forget(l);
    at_buf_free(&l->admin.login);
    free(l);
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
    if (at_members_refuse_removed(l)) {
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
    at_peers_to_leader(l);
}

/**
 * Lets a worker or manager in once the masters agree on its epoch: a newer one
 * fences the one before. One that reconnects with the epoch it has changes
 * nothing; one that would replace a connected one, but only stands by, is told
 * where that one is.
 * @param l        its link
 * @param epoch    the epoch it holds, or 0
 * @param standby  whether it only stands by
 */
static void hello_fenced(at_link *l, uint64_t epoch, int standby) {
    const char *id = at_link_id(l);
    if (epoch && at_fence_current(at_master_cluster()->fence, l->role, id, epoch)) {
        at_peers_admitted(l, epoch);
        return;
    }

    const at_link *there = at_peers_find(l->role, id);
    if (!epoch && standby && there) {
        char where[64];
        at_link_address(there, where, sizeof where);
        at_link_reject(l, AT_REJECT_BUSY, where, "another instance is connected");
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
    at_link *l = add_link(p, at_peer_role(p));
    if (at_peers_is_blocked(at_peer_conn(p), NULL)) {
        refuse_blocked(l);
        return;
    }

    /* Every manager uses the API (docs/managers.md); no master lets one in
     * through a session, so it learns that wherever it connects. */
    if (l->role == AT_ROLE_MANAGER) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "managers use the master's API, not a session");
        return;
    }

    /* Only a leader lets workers and admins in. */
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
    hello_fenced(l, epoch, at_peer_standby(p));
}

/**
 * Adds a link for a manager that subscribes through the HTTP API.
 * @param s     its subscription
 * @param id    its ID
 * @param made  when its certificate was made; 0 without TLS
 * @return      its link
 */
at_link *at_peers_api_add(struct at_api_stream *s, const char *id, uint64_t made) {
    at_link *l    = add_link(NULL, AT_ROLE_MANAGER);
    l->api.stream = s;
    l->api.made   = made;
    snprintf(l->api.id, sizeof l->api.id, "%s", id);
    return l;
}

/**
 * Lets in a manager that subscribes through the HTTP API, as at_peers_hello
 * does one that uses a session. Only the leader is asked: the API sends others
 * on before this. It may be refused at once, through its stream.
 * @param l        its link
 * @param epoch    the epoch it holds, or 0
 * @param standby  whether it only stands by
 */
void at_peers_api_hello(at_link *l, uint64_t epoch, int standby) {
    const char *id = l->api.id;
    if (link_blocked(l)) {
        refuse_blocked(l);
        return;
    }
    if (strcmp(id, AT_ADMIN_OWNER) == 0 || at_managers_is_reserved(id)) {
        at_link_reject(l, AT_REJECT_DENIED, NULL, "this manager ID is reserved");
        return;
    }
    hello_fenced(l, epoch, standby);
}

/**
 * Finds the connected instance of a peer that another one would replace.
 * @param l  the new one's link
 * @return   the other's link, or NULL
 */
static at_link *older_instance(const at_link *l) {
    for (at_link *o = links; o; o = o->next) {
        if (o != l && o->role == l->role && at_peers_accepted(o) && strcmp(at_link_id(o), at_link_id(l)) == 0) {
            return o;
        }
    }
    return NULL;
}

/**
 * Lets in a worker or manager with the epoch that the masters agreed on. The
 * one with the newer epoch stays: an older instance is fenced, and the same
 * instance on another connection is replaced. A session does that for other
 * sessions itself; here it is done across the binary protocol and the API.
 * @param l      its link
 * @param epoch  the epoch
 * @return       nonzero if it is in
 */
int at_peers_admitted(at_link *l, uint64_t epoch) {
    at_link *older = older_instance(l);
    if (older && at_link_epoch(older) > epoch) {
        at_link_reject(l, AT_REJECT_FENCED, NULL, "a newer instance is connected");
        return 0;
    }
    if (older && (!l->peer || !older->peer) && at_link_epoch(older) < epoch) {
        at_link_reject(older, AT_REJECT_FENCED, NULL, "a newer instance has taken over");
    } else if (older && (!l->peer || !older->peer)) {
        at_link_reject(older, AT_REJECT_REPLACED, NULL, "this instance has subscribed again");
    }

    int ok = l->peer ? at_peer_accept(l->peer, epoch) == AT_OK : at_api_accept(l, epoch);
    if (ok) {
        at_blocks_send(l);
    }
    return ok;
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
        at_peers_to_leader(l);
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
    at_link *l = at_peer_data(p);
    unlink_link(l);
    at_rollout_closed(p);

    /* Its node is down, unless it already reconnected, or we are the ones
     * shutting down. It is out of the list, so another link of the worker is
     * one that reconnected. */
    if (l->worker.reported && !at_master_stopping() && !at_peers_worker(at_peer_id(p))) {
        at_log("worker %s disconnected (%s)", at_peer_id(p), at_close_reason_name(reason));
        at_master_commit(R_NODE_DOWN, at_peer_id(p), 0, NULL, 0);
    }
    if (l->role == AT_ROLE_WORKER) {
        at_credentials_worker_gone(at_peer_id(p));
    }
    manager_gone(l);
    free_link(l);
}

/**
 * Forgets a manager that used the HTTP API, once its stream has ended. It is
 * only a manager: nothing else has to happen.
 * @param l  its link
 */
void at_peers_api_closed(at_link *l) {
    unlink_link(l);
    manager_gone(l);
    free_link(l);
}
