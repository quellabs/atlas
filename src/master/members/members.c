#include "master/members/members.h"

#include "cli/config.h"
#include "core/util.h"
#include "master/master.h"
#include "master/members/version.h"
#include "master/peers/statuses.h"
#include "master/recovery/recover.h"
#include "master/security/blocks.h"
#include "master/security/credentials.h"
#include "master/security/logins.h"
#include "net/instance.h"
#include "upgrade/rollout.h"
#include "upgrade/updater.h"

#include <stdio.h>
#include <string.h>

static const char *masters[AT_MAX_MASTERS]; /* where to ask to join, without a journal: see at_members_load */
static size_t      nmasters;
static const char *instance_file; /* in our folder, if we have one: see docs/setup.md */
static at_instance kept;          /* what is in it */

/**
 * Adds an address where masters can be asked to let us join.
 * @param address  the address
 * @return         nonzero if there was room for it
 */
int at_members_add_address(const char *address) {
    if (nmasters >= AT_MAX_MASTERS) {
        return 0;
    }
    masters[nmasters++] = address;
    return 1;
}

/**
 * Reads which cluster we belonged to, if we keep that: a master that has lost
 * its journal must not start another one. Exits if the file is not valid.
 */
void at_members_load(void) {
    at_replica_options *options = at_master_options();
    char                why[512];
    instance_file = at_config_instance_file("master");
    if (instance_file && !at_instance_load(&kept, instance_file, why, sizeof why)) {
        at_die("%s", why);
    }
    options->instance = kept.instance;

    /* One master to ask: the one we kept current, or else the one in our
     * settings, which we keep from now on. The list is the journal's. */
    if (kept.master[0] && (!nmasters || strcmp(kept.master, masters[0]) != 0)) {
        masters[1] = masters[0];
        masters[0] = kept.master;
        nmasters   = nmasters ? 2 : 1;
    }
    if (!kept.master[0] && nmasters) {
        snprintf(kept.master, sizeof kept.master, "%s", masters[0]);
    }
    options->masters  = masters;
    options->nmasters = nmasters;
}

/**
 * Chooses the one master to ask to join again: the one that leads, which is
 * there; or, if we lead, the one we kept while we hear from it, or else
 * another one that we hear from. Only a leader hears from every master.
 * @return  its address, or NULL to keep the one we have
 */
static const char *choose_master(void) {
    const at_replica      *r      = at_master_replica();
    const char            *leader = at_replica_leader_address(r);
    const at_raft_members *list   = at_replica_members(r);
    const char            *other  = NULL;
    if (leader || !at_replica_leading(r)) {
        return leader;
    }

    for (size_t i = 0; i < list->n; i++) {
        const at_raft_member *m = &list->members[i];
        if (strcmp(m->id, at_master_options()->id) == 0 || !at_replica_heard(r, m->id)) {
            continue;
        }
        if (strcmp(m->addr, kept.master) == 0) {
            return m->addr;
        }
        other = other ? other : m->addr;
    }
    return other;
}

/**
 * Keeps the one master to ask to join again, should we lose our journal,
 * current in our folder's cluster.json, once we belong to a cluster.
 */
void at_members_keep_master(void) {
    const char *addr = choose_master();
    if (!instance_file || !kept.instance || !addr || strcmp(addr, kept.master) == 0) {
        return;
    }

    snprintf(kept.master, sizeof kept.master, "%s", addr);
    if (!at_instance_save(&kept, instance_file)) {
        at_log("cannot write %s", instance_file);
    }
}

/**
 * Frees what we keep of the masters.
 */
void at_members_free(void) {
    at_instance_free(&kept);
}

/**
 * Tells the server who the masters are, so that workers and managers can find
 * them again.
 */
void at_members_tell(void) {
    const at_raft_members *list = at_replica_members(at_master_replica());
    at_master              all[AT_MAX_MASTERS];
    for (size_t i = 0; i < list->n; i++) {
        all[i] = (at_master){ list->members[i].id, list->members[i].addr, list->members[i].api, (uint8_t)(list->members[i].voter != 0), AT_MASTER_DOWN };
    }
    at_server_set_masters(at_master_server(), all, (uint32_t)list->n);

    /* We keep which cluster we belong to, once the journal has one, so that
     * we never start another. Not the masters: the journal has those. */
    if (!instance_file || !list->cluster || kept.instance == list->cluster) {
        return;
    }
    kept.instance = list->cluster;
    if (!at_instance_save(&kept, instance_file)) {
        at_log("cannot write %s", instance_file);
    }
}

/**
 * Tells an admin how a change of masters went.
 * @param l      the admin's link
 * @param error  what went wrong, or NULL
 */
static void answer_change(at_link *l, const char *error) {
    at_master_result m = { error == NULL, error ? error : "" };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_MASTER_RESULT, l->admin.request, &b);
    }
    at_buf_free(&b);
    l->admin.change = 0;
}

/**
 * Refuses a master, if we lead and it was removed from the cluster: it says
 * that it belongs to this one, and the committed list of masters does not
 * have it. Raft does not send it that list, so this is how it learns.
 * @param l  the master's link
 * @return   nonzero if it was refused
 */
int at_members_refuse_removed(at_link *l) {
    const char *id = at_peer_id(l->peer);
    if (l->role != AT_ROLE_MASTER || !at_replica_gone(at_master_replica(), id, at_peer_instance(l->peer)->instance)) {
        return 0;
    }
    at_log("master %s was removed from the cluster, and is told so", id);
    at_link_reject(l, AT_REJECT_REMOVED, NULL, "this master was removed from the cluster");
    return 1;
}

/**
 * Refuses the masters that are connected and were removed: see
 * at_members_refuse_removed.
 */
static void refuse_all_removed(void) {
    for (at_link *l = at_peers_first(); l; l = l->next) {
        if (!l->peer) {
            continue;
        }
        at_members_refuse_removed(l);
    }
}

/**
 * Called when a list of masters has been committed. Admins that waited for
 * that change are told, and masters that it removed.
 * @param index  the number of its entry
 * @param ctx    not used
 */
void at_members_committed(uint64_t index, void *ctx) {
    (void)ctx;
    at_members_tell();
    refuse_all_removed();
    for (at_link *l = at_peers_first(); l; l = l->next) {
        if (l->admin.change != index) {
            continue;
        }
        answer_change(l, NULL);
    }
}

/**
 * Sends a message to a master that has connected to us.
 * @param id   the master's ID
 * @param b    the message
 * @param ctx  not used
 */
void at_members_send(const char *id, const at_buf *b, void *ctx) {
    (void)ctx;
    /* While it reconnects, it may have two sessions. */
    for (const at_link *l = at_peers_first(); l; l = l->next) {
        if (l->role != AT_ROLE_MASTER || !at_peers_accepted(l) || strcmp(at_peer_id(l->peer), id) != 0) {
            continue;
        }
        at_peer_send(l->peer, AT_MSG_RAFT, 0, b);
    }
}

/**
 * Handles a message from another master, on our session with it, that is not
 * about Raft.
 * @param c    the session with it
 * @param f    the message
 * @param ctx  not used
 */
void at_members_other(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    if (f->type == AT_MSG_KEY) {
        at_logins_set_key(f->data, f->len);
        return;
    }
    if (at_updater_message(at_master_net(), (at_line){ .client = c }, f) == AT_UPDATER_RESTART) {
        at_master_stop();
    }
}

/**
 * Answers a master that asks to join the cluster: see docs/setup.md. One that
 * we do not take in is told why, and asks no more.
 * @param p  the master
 * @param f  its JOIN
 */
static void consider_join(at_peer *p, const at_frame *f) {
    at_arena arena = { 0 };
    at_join  m;
    char     from[64], why[256];

    if (at_decode_join(&arena, f->data, f->len, &m) != AT_OK) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
        at_arena_free(&arena);
        return;
    }
    if (!at_master_leading()) {
        at_peers_to_leader(at_peer_data(p));
        at_arena_free(&arena);
        return;
    }

    at_peer_address(p, from, sizeof from);
    if (at_replica_join(at_master_replica(), at_peer_id(p), &m, from, why, sizeof why)) {
        at_log("refusing master %s, which asks to join: %s", at_peer_id(p), why);
        at_peer_reject(p, AT_REJECT_DENIED, NULL, why);
    }
    at_arena_free(&arena);
}

/**
 * Takes note of where managers reach a master now, which it tells the leader.
 * @param p  the master
 * @param f  its MASTER_API
 */
static void consider_api(at_peer *p, const at_frame *f) {
    at_arena      arena = { 0 };
    at_master_api m;
    if (at_decode_master_api(&arena, f->data, f->len, &m) != AT_OK) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
        at_arena_free(&arena);
        return;
    }

    /* It sends it again to whoever leads next. */
    if (at_master_leading()) {
        at_replica_set_api(at_master_replica(), at_peer_id(p), m.api);
    }
    at_arena_free(&arena);
}

/**
 * Handles a message from a master that has connected to us: about Raft,
 * joining, where managers reach it, or an upgrade.
 * @param p  the master
 * @param f  the message
 */
void at_members_message(at_peer *p, const at_frame *f) {
    if (f->type == AT_MSG_RAFT) {
        at_replica_receive(at_master_replica(), at_peer_id(p), f);
        return;
    }
    if (f->type == AT_MSG_JOIN) {
        consider_join(p, f);
        return;
    }

    if (f->type == AT_MSG_MASTER_API) {
        consider_api(p, f);
        return;
    }
    at_rollout_message(p, f);
}

/**
 * Lists the masters for an admin.
 * @param l  the admin's link
 * @param f  the message
 */
void at_members_list(const at_link *l, const at_frame *f) {
    at_buf b = { 0 };
    if (at_replica_list(at_master_replica(), &b)) {
        at_peer_send(l->peer, AT_MSG_MASTERS, f->request_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Checks whether the cluster can do without a master. One whose certificate
 * has just been blocked has been heard lately, but is not connected any more.
 * @param id        its ID
 * @param removing  nonzero if it will not count as a master any more either
 * @return          NULL, also if there is no such master; or why not
 */
const char *at_members_needed(const char *id, int removing) {
    const at_replica      *replica = at_master_replica();
    const at_raft_members *list    = at_replica_members(replica);
    const char            *self    = at_master_options()->id;
    size_t                 voters = 0, others = 0;
    int                    found = 0;

    /* Count the voters that would be left, and those of them that we reach. */
    for (size_t i = 0; i < list->n; i++) {
        const at_raft_member *m = &list->members[i];
        if (strcmp(m->id, id) == 0) {
            found = 1;
            voters += m->voter && !removing;
            continue;
        }

        if (m->voter) {
            voters++;
            others += strcmp(m->id, self) == 0 || (at_replica_heard(replica, m->id) && at_peers_find(AT_ROLE_MASTER, m->id));
        }
    }

    if (!found) {
        return NULL;
    }
    if (at_blocks_pending()) {
        return "another certificate is being blocked; try again";
    }
    if (others < voters / 2 + 1) {
        return "too few of the other masters can be reached";
    }
    return !removing && strcmp(id, self) == 0 ? "that is the master that leads; stop it first, so that another takes over" : NULL;
}

/**
 * Handles an admin's wish to remove a master. The admin is told once the new
 * list of masters is committed.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_members_remove(at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (l->admin.change || at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    l->admin.request = f->request_id;

    const char *error = at_members_needed(m.name, 1);
    if (!error) {
        error = at_replica_remove(at_master_replica(), m.name, &l->admin.change);
    }
    if (error) {
        answer_change(l, error);
        return 1;
    }
    at_log("removing master %s", m.name);
    return 1;
}

/**
 * Starts leading. All workers will connect to us, so until then no node is up.
 */
static void start_leading(void) {
    at_cluster *c   = at_master_cluster();
    uint64_t    now = at_master_now();
    at_log("leading cluster %s: %zu nodes, %zu tasks", at_net_cluster(at_master_net()), c->nnodes, c->ntasks);
    at_statuses_clear();

    for (size_t i = 0; i < c->nnodes; i++) {
        at_node *n    = c->nodes[i];
        n->down_since = now;
        if (n->status == AT_NODE_UP) {
            at_master_commit(R_NODE_DOWN, n->id, 0, NULL, 0);
        }
    }
}

/**
 * Called when we have become the leader, or are it no longer. What we were
 * waiting for as the leader is forgotten: we do not know what happens while
 * we do not lead.
 * @param leading  which of these
 * @param ctx      not used
 */
void at_members_lead(int leading, void *ctx) {
    (void)ctx;
    const at_cluster *c = at_master_cluster();
    at_blocks_reset();
    at_recover_reset(leading);
    at_version_reset();

    /* Workers and managers check which instance of the cluster we lead: the
     * number Raft gave it, which a recovery chose. */
    if (leading) {
        at_server_set_instance(at_master_server(), at_replica_members(at_master_replica())->cluster, c->chain.n, c->chain.statements);
        at_members_tell();
        refuse_all_removed();
        start_leading();
        at_credentials_send_keys();
        return;
    }

    for (at_link *l = at_peers_first(); l; l = l->next) {
        if (l->role == AT_ROLE_MASTER) {
            continue;
        }
        at_peers_to_leader(l);
    }
}
