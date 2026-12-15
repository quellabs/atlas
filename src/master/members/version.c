#include "master/members/version.h"

#include "core/util.h"
#include "master/api/processes.h"
#include "master/master.h"
#include "master/peers/peers.h"
#include "upgrade/rollout.h"

#include <string.h>

/* How long after an upgrade the masters start saving things that the program
 * from before cannot read. Until then that one can be put back. */
#ifndef GO_BACK_MS
#define GO_BACK_MS (10 * 60 * 1000)
#endif

/* Since when, while we lead, a newer version of what we save has been possible;
 * or 0. Only the leader looks at its clock: the others go by the record. */
static uint64_t possible_since;

/**
 * Tells the version of what the masters save.
 * @param ctx  not used
 * @return     the version, or 0 if they have not agreed on one yet
 */
int at_version_get(void *ctx) {
    (void)ctx;
    return at_master_cluster()->version;
}

/**
 * The same, for the rollout.
 * @return  the version
 */
static int get_version(void) {
    return at_version_get(NULL);
}

/**
 * Tells the newest version of what they save that all masters know.
 * @return  the version, or 0 if one of them is not connected
 */
static int common_version(void) {
    const at_raft_members *list    = at_replica_members(at_master_replica());
    int                    version = AT_STATE_VERSION;

    /* A master that is not connected knows none. */
    for (size_t i = 0; i < list->n; i++) {
        if (strcmp(list->members[i].id, at_master_options()->id) == 0) {
            continue;
        }

        const at_link *l      = at_peers_find(AT_ROLE_MASTER, list->members[i].id);
        int            theirs = l ? at_peer_program(l->peer)->state : 0;
        version               = theirs < version ? theirs : version;
    }
    return version;
}

/**
 * Lets all masters save in a newer version, if each of them knows it and
 * nobody needs to go back to the program from before: the upgrade has ended
 * well, some time ago. A new cluster has nothing to go back to.
 * @param now  the time
 */
void at_version_raise(uint64_t now) {
    int version = common_version();
    if (version <= at_master_cluster()->version || !at_rollout_settled()) {
        possible_since = 0;
        return;
    }

    possible_since = possible_since ? possible_since : now;
    if (!at_master_cluster()->version || now - possible_since >= GO_BACK_MS) {
        at_log("saving in version %d from now on", version);
        at_master_commit(R_VERSION, "", (uint64_t)version, NULL, 0);
        possible_since = 0;
    }
}

/**
 * Forgets since when a newer version has been possible: we do not lead, or
 * have just started to.
 */
void at_version_reset(void) {
    possible_since = 0;
}

/**
 * Counts the servers that an upgrade may have to list.
 * @return  how many there are at most
 */
static size_t count_servers(void) {
    return at_replica_members(at_master_replica())->n + at_master_cluster()->nnodes + at_processes_list(NULL);
}

/**
 * Describes a server that is connected with a session, if it is.
 * @param role   its role
 * @param id     its ID
 * @param l      its link, or NULL
 * @param ready  whether it does its work
 * @return       the server
 */
static at_rollout_server with_session(int role, const char *id, const at_link *l, int ready) {
    at_peer *peer = l ? l->peer : NULL;
    return (at_rollout_server){ role, id, "", "", peer, peer, peer ? at_peer_program(peer) : NULL, 0, ready };
}

/**
 * Lists all servers of the cluster, for upgrades: the masters, the workers of
 * all nodes, and the processes of managers that have registered.
 * @param n  set to how many
 * @return   the servers, to be freed
 */
static at_rollout_server *list_servers(size_t *n) {
    const at_raft_members *list = at_replica_members(at_master_replica());
    const at_cluster      *c    = at_master_cluster();
    at_rollout_server     *all  = at_xcalloc(count_servers() + 1, sizeof *all);
    *n                          = 0;

    for (size_t i = 0; i < list->n; i++) {
        const char    *id = list->members[i].id;
        const at_link *l  = at_peers_find(AT_ROLE_MASTER, id);
        all[(*n)++]       = with_session(AT_ROLE_MASTER, id, l, at_replica_heard(at_master_replica(), id));
        all[*n - 1].us    = strcmp(id, at_master_options()->id) == 0;
    }

    for (size_t i = 0; i < c->nnodes; i++) {
        const at_link *l = at_peers_worker(c->nodes[i]->id);
        all[(*n)++]      = with_session(AT_ROLE_WORKER, c->nodes[i]->id, l, l && l->worker.reported);
    }
    *n += at_processes_list(all + *n);
    return all;
}

/**
 * Starts the rollout, which upgrades the servers of the cluster.
 */
void at_version_start(void) {
    at_rollout_start(&(at_rollout_host){ at_master_net(), list_servers, get_version, at_master_stop, at_processes_order, at_processes_forget });
}
