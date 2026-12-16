#include "master/api/events.h"

#include "core/util.h"
#include "manager/lines.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- claims that wait for an answer ---- */

/**
 * Keeps a claim until it has been answered, as the answer says which of its
 * tasks it is about. One that is sent again is kept once.
 * @param s      the stream
 * @param claim  the claim, encoded; copied
 * @param seq    its ID
 * @return       0 if too many wait already
 */
int at_events_claim_sent(at_api_stream *s, const at_buf *claim, uint64_t seq) {
    for (size_t i = 0; i < s->nclaims; i++) {
        if (s->claims[i].seq == seq) {
            return 1;
        }
    }
    if (s->nclaims == AT_API_CLAIMS) {
        return 0;
    }

    s->claims       = at_xrealloc(s->claims, (s->nclaims + 1) * sizeof *s->claims);
    at_api_claim *c = &s->claims[s->nclaims++];
    memset(c, 0, sizeof *c);
    c->seq = seq;
    at_buf_add(&c->claim, claim->data, claim->len);
    return 1;
}

/**
 * Forgets every claim of a stream, as it ends.
 * @param s  the stream
 */
void at_events_forget(at_api_stream *s) {
    for (size_t i = 0; i < s->nclaims; i++) {
        at_buf_free(&s->claims[i].claim);
    }
    free(s->claims);
    s->claims  = NULL;
    s->nclaims = 0;
}

/**
 * Tells what became of a claim, and forgets it. A claim made on another stream
 * of the same instance, before it subscribed again, is not known here: its
 * answer names no task.
 * @param out    the buffer
 * @param s      the stream
 * @param b      the answer, an at_claim_result
 * @param arena  owns what is decoded
 * @return       nonzero if it is valid
 */
static int answer(at_buf *out, at_api_stream *s, const at_buf *b, at_arena *arena) {
    at_claim_result r;
    at_claim        claim;
    const char     *task = NULL;
    char            id[24];
    if (at_decode_claim_result(arena, b->data, b->len, &r) != AT_OK) {
        return 0;
    }

    /* The claim, if this stream sent it. */
    size_t i = 0;
    while (i < s->nclaims && s->claims[i].seq != r.seq) {
        i++;
    }
    if (i < s->nclaims && at_decode_claim(arena, s->claims[i].claim.data, s->claims[i].claim.len, &claim) == AT_OK) {
        task = at_claim_task(&r, &claim);
    }

    snprintf(id, sizeof id, "%llu", (unsigned long long)r.seq);
    at_line_claim(out, id, at_claim_reason(r.code), task, r.message);
    if (i < s->nclaims) {
        at_buf_free(&s->claims[i].claim);
        s->claims[i] = s->claims[--s->nclaims];
    }
    return 1;
}

/* ---- the rest ---- */

/**
 * Turns what the cluster is into an event: a node, a task, a manager, the
 * state of a recovery, or that everything has been told.
 * @param out    the buffer
 * @param type   the message type
 * @param b      the message
 * @param arena  owns what is decoded
 * @return       nonzero if it is one of those, and valid
 */
static int encode_state(at_buf *out, uint16_t type, const at_buf *b, at_arena *arena) {
    at_node_info      node;
    at_task_info      task;
    at_manager_status manager;
    at_recovery_state recovery;

    if (type == AT_MSG_NODE && at_decode_node_info(arena, b->data, b->len, &node) == AT_OK) {
        at_line_node(out, &node);
        return 1;
    }
    if (type == AT_MSG_TASK && at_decode_task_info(arena, b->data, b->len, &task) == AT_OK) {
        at_line_task(out, &task);
        return 1;
    }

    /* Whether a manager is connected. */
    if (type == AT_MSG_MANAGER_STATUS && at_decode_manager_status(arena, b->data, b->len, &manager) == AT_OK) {
        at_line_manager(out, &manager);
        return 1;
    }

    /* Whether claims wait for a recovery, and that everything has been told. */
    if (type == AT_MSG_RECOVERY && at_decode_recovery_state(arena, b->data, b->len, &recovery) == AT_OK) {
        at_line_recovery(out, &recovery);
        return 1;
    }
    if (type == AT_MSG_SYNCED) {
        at_line_ready(out);
        return 1;
    }
    return 0;
}

/**
 * Turns a text into an event: the manager's document or secret, or the output
 * of the task that it asked for.
 * @param out    the buffer
 * @param s      the stream
 * @param type   the message type
 * @param b      the message
 * @param arena  owns what is decoded
 * @return       nonzero if it is one of those, and valid
 */
static int encode_text(at_buf *out, at_api_stream *s, uint16_t type, const at_buf *b, at_arena *arena) {
    at_document  text;
    at_log_lines log;
    if (type == AT_MSG_LOG && at_decode_log_lines(arena, b->data, b->len, &log) == AT_OK) {
        at_line_log(out, s->log_task, log.ok, log.data, log.len);
        s->log_task[0] = '\0';
        return 1;
    }

    int ours = type == AT_MSG_DOCUMENT || type == AT_MSG_SECRET;
    if (ours && at_decode_document(arena, b->data, b->len, &text) == AT_OK) {
        at_line_text(out, type == AT_MSG_SECRET ? "secret" : "document", text.data, text.len);
        return 1;
    }
    return 0;
}

/**
 * Turns a message that the master sends a manager into the event that tells a
 * manager the same. Messages that it has no use for, such as that its document
 * was stored, are not told.
 * @param out   the buffer, to which the event is added
 * @param s     the stream
 * @param type  the message type
 * @param b     the message
 * @return      nonzero if there is an event
 */
int at_events_encode(at_buf *out, at_api_stream *s, uint16_t type, const at_buf *b) {
    at_arena arena = { 0 };
    int      ok    = type == AT_MSG_CLAIM_RESULT ? answer(out, s, b, &arena) : encode_state(out, type, b, &arena) || encode_text(out, s, type, b, &arena);
    at_arena_free(&arena);
    return ok;
}
