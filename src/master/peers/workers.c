#include "master/peers/workers.h"

#include "core/util.h"
#include "master/master.h"
#include "master/peers/logs.h"
#include "master/recovery/joining.h"
#include "master/security/credentials.h"
#include "net/block.h"
#include "net/instance.h"
#include "net/proof.h"

#include <string.h>

/**
 * Tells a task's worker to start it, if the worker is connected, with the
 * proof that we gave it to that node: see docs/recovery.md. We sign it when
 * we send it, as a signature differs each time, and every master must apply
 * the claim alike.
 * @param t  the task
 */
void at_workers_start(const at_cluster_task *t) {
    static uint8_t signature[AT_MAX_SIGNATURE];
    const char    *tls = at_master_tls_dir();
    at_link       *l   = at_peers_worker(t->node->id);
    at_buf         b = { 0 }, own = { 0 };
    at_task_proof  m = {
        t->spec, at_replica_members(at_master_replica())->cluster, { NULL, 0 },
          NULL, 0
    };
    if (!l) {
        return;
    }

    /* Without our certificate the task goes without proof. */
    if (tls && at_cert_read(tls, &own)) {
        at_cert cert = { own.data, (uint32_t)own.len };
        if (!at_proof_sign(&m, at_net_cluster(at_master_net()), t->node->id, &cert, tls, signature)) {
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
 * Sends a worker a message about a task, if the worker is connected.
 * @param node  the node's ID
 * @param type  the message type
 * @param ref   the task
 */
static void send_ref(const char *node, uint16_t type, const at_task_ref *ref) {
    at_link *l = at_peers_worker(node);
    at_buf   b = { 0 };
    if (l && at_encode_task_ref(&b, ref) == AT_OK) {
        at_peer_send(l->peer, type, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells a task's worker to stop it, if the worker is connected.
 * @param t  the task
 */
void at_workers_stop(const at_cluster_task *t) {
    at_task_ref ref = { t->spec.owner, t->spec.task.id };
    send_ref(t->node->id, AT_MSG_TASK_STOP, &ref);
}

/**
 * Answers a worker that told us about a task, with what we want done with it.
 * @param node  the node's ID
 * @param s     what the worker said
 */
void at_workers_answer(const char *node, const at_task_status *s) {
    const at_cluster_task *t = at_cluster_find_task(at_master_cluster(), s->task.owner, s->task.id);
    if (!t && at_task_final(s->state)) {
        send_ref(node, AT_MSG_TASK_FORGET, &s->task); /* as we did */
        return;
    }

    /* Perhaps this master has an old journal. Killing what we don't know
     * would then kill what was started since. */
    if (!t) {
        if (at_master_leading()) {
            at_log("warning: node %s has unknown task %s/%s; leaving it alone", node, s->task.owner, s->task.id);
        }
        return;
    }

    /* It runs on the wrong node, or should have ended. */
    if (strcmp(t->node->id, node) != 0 || at_task_final(t->state)) {
        send_ref(node, at_task_final(s->state) ? AT_MSG_TASK_FORGET : AT_MSG_TASK_STOP, &s->task);
    }
}

/**
 * Tells a worker that came from an instance before ours that its node has
 * joined, so that it forgets that instance.
 * @param node  its node
 */
void at_workers_joined(const char *node) {
    at_link *l    = at_peers_worker(node);
    at_buf   none = { 0 };
    if (!l) {
        return;
    }

    const at_instance *in = at_peer_instance(l->peer);
    if (at_joining_is_before(in->instance) || in->from) {
        at_peer_send(l->peer, AT_MSG_JOINED, 0, &none);
    }
}

/**
 * Handles a worker's report on its node. It makes the node up, unless the
 * node has to join a recovered instance first.
 * @param l      the worker's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_report(at_link *l, const at_frame *f, at_arena *arena) {
    at_node_report m;
    if (f->len > AT_MAX_RECORD || at_decode_node_report(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (at_joining_must_wait(l, &m) || at_joining_hold(l, f, &m)) {
        return 1;
    }

    l->worker.reported = 1;
    at_joining_forget(l);
    at_master_commit(R_NODE_UP, at_peer_id(l->peer), 0, f->data, f->len);
    return 1;
}

/**
 * Handles a worker's news about a task. While it sends its tasks to join a
 * recovered instance, its next report tells instead.
 * @param l      the worker's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_status(const at_link *l, const at_frame *f, at_arena *arena) {
    at_task_status m;
    if (!l->worker.reported) {
        return l->worker.asked;
    }
    if (at_decode_task_status(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    at_master_commit(R_TASK_STATUS, at_peer_id(l->peer), 0, f->data, f->len);
    return 1;
}

/**
 * Handles a message from a worker. It is decoded here as well as when it is
 * applied, so that only valid messages are recorded.
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_workers_message(at_link *l, const at_frame *f, at_arena *arena) {
    const char *id = at_peer_id(l->peer);
    switch (f->type) {
    case AT_MSG_NODE_REPORT:
        return got_report(l, f, arena);

    case AT_MSG_TASK_RECORD:
        return l->worker.asked && at_joining_record(l, f, arena);

    case AT_MSG_BLOCK_SET:
        at_joining_late_blocks(l, f);
        return 1;

    case AT_MSG_TASK_STATUS:
        return got_status(l, f, arena);

    case AT_MSG_LOG:
        return at_logs_pass(id, f, arena);

    case AT_MSG_LOGIN_GET:
        return at_credentials_give(l, f, arena);

    case AT_MSG_LOGIN_CHECKED:
        return at_credentials_checked(id, f, arena);

    default:
        return 0;
    }
}

/**
 * Declares nodes lost whose worker has been disconnected for too long. The
 * leader does this; the others follow the journal.
 * @param now      the time
 * @param lost_ms  how long is too long, in milliseconds (--lost-after)
 */
void at_workers_find_lost(uint64_t now, uint64_t lost_ms) {
    const at_cluster *c = at_master_cluster();
    for (size_t i = 0; i < c->nnodes; i++) {
        at_node *n = c->nodes[i];
        if (n->status != AT_NODE_DOWN || now - n->down_since < lost_ms) {
            continue;
        }
        n->down_since = now; /* ask once */
        at_log("node %s is lost", n->id);
        at_master_commit(R_NODE_LOST, n->id, 0, NULL, 0);
    }
}
