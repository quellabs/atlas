#include "master/peers/logs.h"

#include "master/api/output.h"
#include "master/master.h"

#include <stdio.h>
#include <string.h>

/**
 * Tells someone why they do not get the output of a task.
 * @param l    the link of who asked for it
 * @param why  the reason
 */
static void refuse_logs(const at_link *l, const char *why) {
    at_log_lines m = { 0, (const uint8_t *)why, (uint32_t)strlen(why) };
    at_buf       b = { 0 };
    if (at_encode_log_lines(&b, &m) == AT_OK) {
        at_link_send(l, AT_MSG_LOG, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles a request for the output of a task: passes it on to the task's
 * worker. A manager may only ask for that of its own.
 * @param l      the link of who asks
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_logs_ask(at_link *l, const at_frame *f, at_arena *arena) {
    at_log_request m;
    if (at_decode_log_request(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (l->role != AT_ROLE_ADMIN && strcmp(m.task.owner, at_link_id(l)) != 0) {
        return 0;
    }

    const at_cluster_task *t = at_cluster_find_task(at_master_cluster(), m.task.owner, m.task.id);
    if (!t) {
        refuse_logs(l, "there is no such task");
        return 1;
    }
    const at_link *worker = at_peers_worker(t->node->id);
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
 * @param node   the node that sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_logs_pass(const char *node, const at_frame *f, at_arena *arena) {
    at_log_lines m;
    at_buf       b = { 0 };
    if (at_decode_log_lines(arena, f->data, f->len, &m) != AT_OK || at_encode_log_lines(&b, &m) != AT_OK) {
        at_buf_free(&b);
        return 0;
    }

    /* Whoever asked has the nonce that the worker answers to, and waits for
     * this node. */
    for (at_link *l = at_peers_first(); l; l = l->next) {
        if (l->nonce != f->request_id || strcmp(l->logs_of, node) != 0) {
            continue;
        }
        l->logs_of[0] = '\0';
        at_link_send(l, AT_MSG_LOG, 0, &b);
    }
    at_buf_free(&b);

    /* Or the admins' page asked, which has no link. */
    at_output_got(f->request_id, node, &m);
    return 1;
}
