#include "master/recovery/joining.h"

#include "core/util.h"
#include "master/master.h"
#include "master/security/blocks.h"
#include "net/block.h"
#include "net/instance.h"
#include "net/proof.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * Checks whether an instance is one that the cluster's instance follows from.
 * @param instance  the instance, or 0
 * @return          nonzero if it is
 */
int at_joining_is_before(uint64_t instance) {
    const at_chain *chain = &at_master_cluster()->chain;
    for (uint32_t i = 0; instance && i < chain->n; i++) {
        if (chain->statements[i].previous == instance) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks whether a worker comes from an instance before ours.
 * @param l  its link
 * @return   nonzero if it does
 */
static int comes_from_before(const at_link *l) {
    const at_instance *in = at_peer_instance(l->peer);
    return at_joining_is_before(in->instance) || at_joining_is_before(in->from);
}

/**
 * Checks whether an admin trusts a worker's node, now or since before.
 * @param l  the worker's link
 * @return   nonzero if one does
 */
static int is_trusted(const at_link *l) {
    const at_node *n = at_cluster_node(at_master_cluster(), at_peer_id(l->peer));
    return l->worker.trusted || (n && n->trusted_by[0]);
}

/**
 * Asks a worker for its tasks, and to report again.
 * @param l  its link
 */
static void ask_records(at_link *l) {
    at_buf none     = { 0 };
    l->worker.asked = 1;
    at_peer_send(l->peer, AT_MSG_RECORDS, 0, &none);
}

/**
 * Forgets what a worker sent of its tasks, and its report.
 * @param l  its link
 */
void at_joining_forget(at_link *l) {
    for (size_t i = 0; i < l->worker.nrecords; i++) {
        at_buf_free(&l->worker.records[i]);
    }
    free(l->worker.records);
    free(l->worker.refused);
    l->worker.records  = NULL;
    l->worker.refused  = NULL;
    l->worker.nrecords = 0;
    at_buf_free(&l->worker.report);
}

/**
 * Decides whether a worker's report has to wait: its node has containers, and
 * has not joined this instance since it was recovered. It is asked for its
 * tasks first, and reports again after them.
 * @param l  its link
 * @param m  its report
 * @return   nonzero if it has to
 */
int at_joining_must_wait(at_link *l, const at_node_report *m) {
    const at_cluster *c  = at_master_cluster();
    const char       *id = at_peer_id(l->peer);
    const at_node    *n  = at_cluster_node(c, id);
    if (!c->chain.n || (n && n->joined) || l->worker.asked || !m->ntasks) {
        return 0;
    }
    at_log("node %s has %u containers; taking them over", id, (unsigned)m->ntasks);
    ask_records(l);
    return 1;
}

/**
 * Checks whether a master's certificate was blocked in the history that the
 * recovery started from; blocks that came after do not count.
 * @param who  the master
 * @return     nonzero if it was
 */
static int blocked_in_history(const at_signer *who) {
    const at_cluster *c       = at_master_cluster();
    at_arena          arena   = { 0 };
    at_block_set      history = { 0 };
    int               blocked = at_decode_block_set(&arena, c->history.data, c->history.len, &history) == AT_OK && at_block_set_blocks(&history, who->id, who->made);
    at_arena_free(&arena);
    return blocked;
}

/**
 * Says why a task that a worker sent cannot be taken over: see
 * docs/recovery.md. The worker must come from an instance before ours, and the
 * task must have the proof of a master of this cluster, made for this node.
 * That master's certificate must be valid now, and not blocked by the history
 * that the recovery started from.
 * @param l    the worker's link
 * @param m    the task
 * @param who  set to the master that signed it
 * @return     NULL, or why not
 */
static const char *check_record(const at_link *l, const at_task_proof *m, at_signer *who) {
    const at_net *net     = at_master_net();
    uint64_t      current = at_replica_members(at_master_replica())->cluster;
    if (!comes_from_before(l)) {
        return "its worker cannot show that it comes from an instance of this cluster";
    }
    if (!at_proof_check(at_net_tls(net), at_net_cluster(net), at_peer_id(l->peer), m, who)) {
        return "it has no valid proof that a master of this cluster gave it to this node";
    }
    if (!at_tls_signer_valid(who, (uint64_t)time(NULL))) {
        return "the certificate of the master that signed it is not valid now: it has expired, or is not valid yet";
    }

    /* Signed in our instance, or in one that ours follows. */
    if (m->instance != current && !at_joining_is_before(m->instance)) {
        return "a master of another instance signed it";
    }
    return blocked_in_history(who) ? "the master that signed it was blocked when the cluster was recovered" : NULL;
}

/**
 * Records that a node has a task, which is taken over.
 * @param node  the node
 * @param m     the task, and whose proof it had
 */
static void commit_adopt(const char *node, const at_adopt *m) {
    at_buf b = { 0 };
    if (at_encode_adopt(&b, m) == AT_OK) {
        at_master_commit(R_ADOPT, node, 0, b.data, b.len);
    }
    at_buf_free(&b);
}

/**
 * Takes over a task that a worker sent, if it may be. One that is known
 * already is not: on another node, the general rule stops this container
 * once the node is up (docs/worker.md).
 * @param l  the worker's link
 * @param m  the task
 * @return   nonzero if it cannot be taken over, which may make its node
 *           unverified: see at_joining_hold
 */
static int take_record(const at_link *l, const at_task_proof *m) {
    const char            *node  = at_peer_id(l->peer);
    const at_cluster_task *known = at_cluster_find_task(at_master_cluster(), m->start.owner, m->start.task.id);
    at_adopt               a     = { m->start, "", 0 };
    at_signer              who;
    if (known) {
        if (strcmp(known->node->id, node) != 0) {
            at_log("warning: node %s has a container of task %s/%s, which node %s has: it is not taken over, and is stopped", node, m->start.owner, m->start.task.id, known->node->id);
        }
        return 0;
    }

    /* An admin vouches for it instead of a proof. */
    if (is_trusted(l)) {
        commit_adopt(node, &a);
        return 0;
    }

    const char *why = check_record(l, m, &who);
    if (why) {
        at_log("warning: task %s/%s on node %s is not taken over: %s", m->start.owner, m->start.task.id, node, why);
        return 1;
    }

    /* A block after the recovery does not stop it, but an admin should know. */
    a.by      = who.id;
    a.by_made = who.made;
    if (at_cluster_is_blocked(at_master_cluster(), who.id, who.made)) {
        at_log("warning: task %s/%s on node %s is taken over, but master %s, which signed it, was blocked after the recovery: look at it", m->start.owner, m->start.task.id, node, who.id);
    }
    commit_adopt(node, &a);
    return 0;
}

/**
 * Handles a task that a worker sent after we asked, and keeps it in case an
 * admin trusts the node.
 * @param l      the worker's link
 * @param f      the message, an at_task_proof
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_joining_record(at_link *l, const at_frame *f, at_arena *arena) {
    at_link_worker *w = &l->worker;
    at_task_proof   m;
    if (f->len > AT_MAX_RECORD || at_decode_task_proof(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    /* After the report it is the answer to a question that we asked twice. */
    if (w->reported) {
        return 1;
    }

    /* Whether it was refused only counts once the report says if it runs.
     * One too many to keep counts as if it did. */
    int refused = take_record(l, &m);
    if (w->nrecords >= AT_MAX_REPORTED_TASKS) {
        w->unverified |= refused;
        return 1;
    }

    w->records              = at_xrealloc(w->records, (w->nrecords + 1) * sizeof *w->records);
    w->refused              = at_xrealloc(w->refused, (w->nrecords + 1) * sizeof *w->refused);
    w->refused[w->nrecords] = (uint8_t)refused;
    at_buf *b               = &w->records[w->nrecords++];
    *b                      = (at_buf){ 0 };
    at_buf_add(b, f->data, f->len);
    return 1;
}

/**
 * Finds the task that a worker sent for a container.
 * @param l      its link
 * @param s      a container, from its report
 * @param arena  owns what is decoded
 * @return       its index in the worker's records, or -1 if it sent none
 */
static long find_record(const at_link *l, const at_task_status *s, at_arena *arena) {
    for (size_t i = 0; i < l->worker.nrecords; i++) {
        const at_buf *b = &l->worker.records[i];
        at_task_proof m;
        if (at_decode_task_proof(arena, b->data, b->len, &m) == AT_OK && strcmp(m.start.owner, s->task.owner) == 0 && strcmp(m.start.task.id, s->task.id) == 0) {
            return (long)i;
        }
    }
    return -1;
}

/**
 * Counts the containers that run, and whose task cannot be taken over. One
 * that has ended does not count: nothing of it runs (docs/recovery.md).
 * @param l  the worker's link
 * @param m  its report
 * @return   how many
 */
static uint32_t count_refused(const at_link *l, const at_node_report *m) {
    at_arena arena = { 0 };
    uint32_t n     = 0;
    for (uint32_t i = 0; i < m->ntasks; i++) {
        if (m->tasks[i].state != AT_TASK_RUNNING) {
            continue;
        }
        long r = find_record(l, &m->tasks[i], &arena);
        n += r >= 0 && l->worker.refused[r];
    }

    at_arena_free(&arena);
    return n;
}

/**
 * Counts the containers that run and do not say which task they are: their
 * label is missing, or of an older version. Managers would see them as gone
 * if the node were up.
 * @param l  the worker's link
 * @param m  its report
 * @return   how many
 */
static uint32_t count_unknown(const at_link *l, const at_node_report *m) {
    at_arena arena = { 0 };
    uint32_t n     = 0;
    for (uint32_t i = 0; i < m->ntasks; i++) {
        const at_task_status *s = &m->tasks[i];
        if (s->state == AT_TASK_RUNNING && !at_cluster_find_task(at_master_cluster(), s->task.owner, s->task.id) && find_record(l, s, &arena) < 0) {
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
 * @param l  its link
 * @param f  its report
 * @param m  that, decoded
 * @return   nonzero if it waits
 */
int at_joining_hold(at_link *l, const at_frame *f, const at_node_report *m) {
    const char *id = at_peer_id(l->peer);
    if (!l->worker.asked || is_trusted(l)) {
        return 0;
    }
    /* Only containers that run count; once unverified, it stays so. */
    if (!l->worker.unverified && !count_unknown(l, m) && !count_refused(l, m)) {
        return 0;
    }

    at_log("warning: node %s cannot show where all its containers come from; it is unverified until an admin decides: atlas nodes trust %s", id, id);
    l->worker.unverified = 1;
    l->worker.report.len = 0;
    at_buf_add(&l->worker.report, f->data, f->len);
    at_master_commit(R_NODE_UNVERIFIED, id, 0, f->data, f->len);
    return 1;
}

/**
 * Takes the blocks that a worker brought after a recovery, which it kept from
 * an instance before: the recovery may have missed them. They apply from now
 * on; they do not change the recovery's history. See docs/recovery.md.
 * @param l  the worker's link
 * @param f  the message, an at_block_set
 */
void at_joining_late_blocks(const at_link *l, const at_frame *f) {
    at_arena     arena = { 0 };
    at_block_set m;
    if (!at_master_cluster()->chain.n || !comes_from_before(l)) {
        return;
    }

    if (at_decode_block_set(&arena, f->data, f->len, &m) == AT_OK) {
        for (uint32_t i = 0; i < m.nblocks; i++) {
            at_blocks_take_late(at_peer_id(l->peer), &m, &m.blocks[i]);
        }
    }
    at_arena_free(&arena);
}

/**
 * Finds the worker of an unverified node, which says what it has.
 * @param node  the node
 * @param why   set to why there is none
 * @return      its link, or NULL
 */
static at_link *unverified_worker(const char *node, const char **why) {
    const at_node *n = at_cluster_node(at_master_cluster(), node);
    at_link       *w = at_peers_worker(node);
    if (!n || n->status != AT_NODE_UNVERIFIED) {
        *why = "the node is not unverified";
        return NULL;
    }

    /* Only its report says what there is to trust. */
    if (!w || !w->worker.unverified || !w->worker.report.len) {
        *why = "its worker is not connected; it has to be, to say what it has";
        return NULL;
    }
    return w;
}

/**
 * Lists the tasks that trusting a node would take over: those that its
 * worker sent, and that we do not know yet.
 * @param w      the worker's link
 * @param arena  owns what is decoded
 * @param out    set to the list; its tasks are to be freed
 */
static void list_records(const at_link *w, at_arena *arena, at_trust_list *out) {
    const at_link_worker *k = &w->worker;
    at_node_report        report;
    out->tasks = at_xcalloc(k->nrecords + 1, sizeof *out->tasks);
    for (size_t i = 0; i < k->nrecords; i++) {
        at_task_proof m;
        if (at_decode_task_proof(arena, k->records[i].data, k->records[i].len, &m) == AT_OK && !at_cluster_find_task(at_master_cluster(), m.start.owner, m.start.task.id)) {
            out->tasks[out->ntasks++] = m.start;
        }
    }

    if (at_decode_node_report(arena, k->report.data, k->report.len, &report) == AT_OK) {
        out->others = count_unknown(w, &report);
    }
}

/**
 * Tells an admin which containers trusting a node would take over.
 * @param l      the admin's link
 * @param f      the message, an at_document named after the node
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_joining_containers(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document   m;
    at_trust_list list = { "", NULL, 0, 0 };
    const char   *why  = NULL;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const at_link *w = unverified_worker(m.name, &why);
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
 * @param l      the admin's link
 * @param f      the message, an at_document named after the node
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_joining_trust(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    const char *why = NULL;
    const char *by  = at_peer_id(l->peer);
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    at_link *w = unverified_worker(m.name, &why);
    if (!w) {
        at_peers_outcome(l, AT_MSG_NODE_TRUST, f->request_id, 0, why);
        return 1;
    }

    /* Recorded first, so that a leader that takes over after a crash still knows. */
    at_master_commit(R_TRUST, m.name, l->nonce, by, strlen(by));
    w->worker.trusted    = 1;
    w->worker.unverified = 0;
    at_joining_forget(w);
    ask_records(w);
    return 1;
}
