#include "master/recovery/recover.h"

#include "core/util.h"
#include "master/master.h"
#include "master/peers/watch.h"
#include "master/recovery/census.h"
#include "master/security/blocks.h"
#include "net/block.h"
#include "net/instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static at_heard heard;      /* workers, while no master leads */
static uint64_t recovering; /* the nonce of who recovers the cluster, until that is committed */

/**
 * Notes what a worker says about itself while no master leads, for a recovery.
 * It is told to try again later, and then brings the blocks it keeps: see
 * at_heard_note.
 * @param p  the worker
 */
void at_recover_listen(const at_peer *p) {
    const at_net      *net = at_master_net();
    const at_instance *in  = at_peer_instance(p);
    if (at_replica_has_leader(at_master_replica())) {
        return;
    }
    int valid = !in->instance || at_chain_valid(at_net_tls(net), at_net_cluster(net), in->instance, in->generation, in->chain, in->nchain);
    at_heard_note(&heard, at_peer_id(p), in, at_peer_containers(p), valid, at_peer_with_blocks(p));
    at_heard_blocks(&heard, at_net_tls(net), at_net_cluster(net), &in->blocks);
}

/**
 * Forgets who was recovering the cluster: we have started to lead, or stopped.
 * A leader does not need what workers said while none led.
 * @param leading  whether we lead now
 */
void at_recover_reset(int leading) {
    recovering = 0;
    if (leading) {
        at_heard_clear(&heard);
    }
}

/**
 * Tells the instance of our journal, if we have one.
 * @param in  set to it, to be freed
 * @return    in, or NULL if we have no journal
 */
static const at_instance *journal_instance(at_instance *in) {
    const at_raft_members *list = at_replica_members(at_master_replica());
    memset(in, 0, sizeof *in);
    if (!list->n) {
        return NULL;
    }
    at_instance_set(in, list->cluster, at_master_cluster()->chain.n, 0, at_master_cluster()->chain.statements);
    return in;
}

/**
 * Fills in what a census says of the workers that were heard, and of the
 * nodes in our journal that were not.
 * @param m       the census
 * @param follow  the instance that a recovery would follow, or NULL
 */
static void list_heard(at_census *m, const at_instance *follow) {
    const at_cluster *c = at_master_cluster();
    m->workers          = at_xcalloc(heard.n + 1, sizeof *m->workers);
    m->missing          = at_xcalloc(c->nnodes + 1, sizeof *m->missing);
    for (size_t i = 0; i < heard.n; i++) {
        const at_heard_worker *w  = &heard.workers[i];
        m->workers[m->nworkers++] = (at_census_worker){ w->node, w->instance.instance, w->instance.generation, w->containers, (uint8_t)at_heard_reported(w, follow) };
    }

    for (size_t i = 0; i < c->nnodes && m->nmissing < AT_MAX_CENSUS; i++) {
        const at_node *n = c->nodes[i];
        if (n->status != AT_NODE_REMOVED && !at_heard_has(&heard, n->id)) {
            m->missing[m->nmissing++] = n->id;
        }
    }
}

/**
 * Puts together the block history that a recovery would start from: from the
 * blocks that workers brought, and those in our journal.
 * @param arena    owns what is decoded
 * @param out      set to the history; free it with at_block_set_free
 * @param records  set to how many valid blocks it was made of
 * @return         nonzero if it is small enough to keep
 */
static int make_history(at_arena *arena, at_block_set *out, uint32_t *records) {
    const at_net *net  = at_master_net();
    size_t        n    = heard.nblocks;
    at_block_set *sets = at_xcalloc(n + 1, sizeof *sets);
    at_heard_block_sets(&heard, arena, sets);
    at_cluster_block_set(at_master_cluster(), arena, &sets[n]);

    int ok = at_block_history(at_net_tls(net), at_net_cluster(net), sets, n + 1, (uint64_t)time(NULL), out, records);
    free(sets[n].blocks);
    free(sets[n].certs);
    free(sets);
    return ok;
}

/**
 * Fills in what a census says of a cluster that no master leads: which
 * instance a recovery would follow, and from which blocks.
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
 * Fills in whether a master leads, and if none does, what a recovery would
 * start from.
 * @param m        the census
 * @param journal  the instance of our journal, or NULL
 * @param arena    owns what is decoded
 * @param why      set to why there is no instance to follow
 * @param size     room in why
 */
static void fill_census(at_census *m, const at_instance *journal, at_arena *arena, char *why, size_t size) {
    const at_replica *replica = at_master_replica();
    m->journal                = journal != NULL;
    m->instance               = journal ? journal->instance : 0;
    m->generation             = journal ? journal->generation : 0;
    m->leader                 = at_replica_leader_address(replica);
    m->why                    = why;

    if (at_replica_leading(replica)) {
        m->state = at_master_cluster()->recovering ? AT_CENSUS_RECOVERING : AT_CENSUS_LEADS;
        return;
    }
    if (at_replica_has_leader(replica)) {
        m->state = AT_CENSUS_FOLLOWS;
        return;
    }
    lost_census(m, journal, arena, why, size);
}

/**
 * Tells an admin what matters for a recovery: whether a master leads, and if
 * none does, which workers have reported and which instance a recovery would
 * follow.
 * @param l  the admin's link
 * @param f  the message
 */
void at_recover_census(const at_link *l, const at_frame *f) {
    at_census   m = { 0 };
    at_instance own;
    at_arena    arena    = { 0 };
    char        why[512] = "";
    fill_census(&m, journal_instance(&own), &arena, why, sizeof why);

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
 * @param l     the admin's link
 * @param out   set to the address
 * @param size  room in out
 */
static void own_address(const at_link *l, char *out, size_t size) {
    const at_replica_options *options = at_master_options();
    const char               *a       = options->address;
    if (strncmp(a, "0.0.0.0:", 8) != 0 && strncmp(a, "[::]:", 5) != 0) {
        snprintf(out, size, "%s", a);
        return;
    }

    char host[64];
    at_conn_own_addr(at_peer_conn(l->peer), host, sizeof host);
    snprintf(out, size, strchr(host, ':') ? "[%s]:%u" : "%s:%u", host, (unsigned)options->port);
}

/**
 * Checks a recovery statement: it follows the instance that the workers said,
 * our CA signed it, and it has the hash of the block history that comes with
 * it. That history is the one the admin was shown: it is taken as it is, also
 * if more workers reported since.
 * @param r       the statement, with its history
 * @param follow  the instance to follow
 * @param chain   set to the new instance's chain, to be freed
 * @return        NULL, or why it is refused
 */
static const char *check_statement(const at_recover *r, const at_instance *follow, at_chain *chain) {
    const at_net      *net = at_master_net();
    const at_recovery *m   = &r->statement;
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
 * @param l      the admin's link
 * @param rec    the statement, with its block history
 * @param chain  the new instance's chain
 */
static void start_instance(const at_link *l, const at_recover *rec, const at_chain *chain) {
    const at_recovery *m = &rec->statement;
    char               address[AT_ADDR_MAX + 1];
    at_recovered       first = { *chain, rec->history };
    at_buf             b     = { 0 };
    if (at_encode_recovered(&b, &first) != AT_OK || b.len > AT_MAX_RECORD) {
        at_peers_outcome(l, AT_MSG_RECOVER, 0, 0, "the chain and the block history are too long");
        at_buf_free(&b);
        return;
    }

    own_address(l, address, sizeof address);
    at_log("recovering cluster %s as instance %016llx, generation %llu, which follows %016llx; other masters reach this one at %s", m->cluster,
           (unsigned long long)m->instance, (unsigned long long)m->generation, (unsigned long long)m->previous, address);

    /* The admin is told once the record is committed. */
    at_record r = { R_RECOVERY, AT_STATE_VERSION, "", b.data, b.len };
    recovering  = l->nonce;
    at_replica_recover(at_master_replica(), m->instance, address, &r);
    at_heard_clear(&heard);
    at_buf_free(&b);
}

/**
 * Starts a new instance of the cluster, as an admin says with a statement that
 * the CA signed: we are its only master, and its first record is RECOVERY. The
 * admin is told once that is committed.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_recover_start(const at_link *l, const at_frame *f, at_arena *arena) {
    at_recover         m;
    at_instance        own;
    at_chain           chain    = { 0 };
    char               why[512] = "";
    const char        *error    = why;
    const at_instance *follow;
    if (at_decode_recover(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    /* A cluster that a master leads is not lost. */
    if (at_replica_has_leader(at_master_replica())) {
        at_peers_outcome(l, AT_MSG_RECOVER, f->request_id, 0, "a master leads the cluster: it is not lost");
        return 1;
    }

    /* The instance to follow is the one that the workers said. */
    follow = at_heard_follow(&heard, journal_instance(&own), why, sizeof why);
    if (follow) {
        error = check_statement(&m, follow, &chain);
    }

    if (error) {
        at_peers_outcome(l, AT_MSG_RECOVER, f->request_id, 0, error);
    } else {
        start_instance(l, &m, &chain);
    }
    free(chain.statements);
    at_instance_free(&own);
    return 1;
}

/**
 * Handles an admin's word that the recovery is done: claims may be made again.
 * @param l  the admin's link
 * @param f  the message
 */
void at_recover_end(const at_link *l, const at_frame *f) {
    if (!at_master_cluster()->recovering) {
        at_peers_outcome(l, AT_MSG_RECOVERED, f->request_id, 1, "");
        return;
    }
    at_master_commit(R_RECOVERED, "", l->nonce, NULL, 0);
}

/**
 * Applies R_RECOVERY: this is a new instance of the cluster, which every node
 * has to join. Tells whoever recovered it. See docs/recovery.md.
 * @param r  the record
 */
void at_recover_apply(const at_record *r) {
    at_cluster  *c     = at_master_cluster();
    at_arena     arena = { 0 };
    at_recovered m;
    at_buf       chain = { 0 };
    if (at_decode_recovered(&arena, r->data, r->len, &m) != AT_OK || at_encode_chain(&chain, &m.chain) != AT_OK || !at_cluster_recover(c, chain.data, chain.len)) {
        at_die("the journal holds a recovery that is not valid");
    }

    at_blocks_start_history(&m.history);
    at_buf_free(&chain);
    at_arena_free(&arena);

    /* Every node has to join again; until then it is down. */
    if (r->num > (uint64_t)c->version) {
        at_cluster_set_version(c, r->num);
    }
    for (size_t i = 0; i < c->nnodes; i++) {
        c->nodes[i]->down_since = at_master_now();
    }

    const at_recovery *last = &c->chain.statements[c->chain.n - 1];
    at_log("cluster %s is recovering, as instance %016llx, generation %llu: claims are refused until that is done", last->cluster,
           (unsigned long long)last->instance, (unsigned long long)last->generation);
    at_peers_tell_asker(recovering, AT_MSG_RECOVER, 1, "");
    recovering = 0;
    at_watch_recovery();
}

/**
 * Applies R_RECOVERED: claims may be made again. Tells whoever said so.
 * @param r  the record
 */
void at_recover_applied(const at_record *r) {
    at_cluster *c = at_master_cluster();
    if (c->recovering) {
        at_log("the recovery is done: claims are accepted again");
    }
    c->recovering = 0;
    at_peers_tell_asker(r->num, AT_MSG_RECOVERED, 1, "");
    at_watch_recovery();
}
