#include "master/api/calls.h"

#include "core/util.h"
#include "manager/lines.h"
#include "master/api/events.h"
#include "master/peers/managers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Says why a call is not done.
 * @param a        the answer
 * @param status   the HTTP status
 * @param code     why, in a word
 * @param message  for people
 */
static void refuse(at_call_answer *a, int status, const char *code, const char *message) {
    a->status = status;
    a->code   = code;
    snprintf(a->message, sizeof a->message, "%s", message);
}

/**
 * Hands a message to the master, as if a session had sent it.
 * @param s     the stream
 * @param type  the message type
 * @param id    the request ID
 * @param b     the message
 * @param a     set to what to answer
 */
static void hand_on(at_api_stream *s, uint16_t type, uint64_t id, const at_buf *b, at_call_answer *a) {
    at_arena arena = { 0 };
    at_frame f     = { type, 0, id, b->data, b->len };
    if (!at_managers_message(s->link, &f, &arena)) {
        refuse(a, 400, "invalid", "that is not allowed");
    }
    at_arena_free(&arena);
}

/**
 * Reads the ID of a claim: within an instance of a manager, a number above 0
 * that it does not use for another claim (docs/managers.md).
 * @param text  the ID, as JSON
 * @return      the number, or 0 if it is not one
 */
static uint64_t claim_number(const char *text) {
    char *end;
    if (!text || text[0] < '1' || text[0] > '9') {
        return 0;
    }
    unsigned long long n = strtoull(text, &end, 10);
    return *end ? 0 : (uint64_t)n;
}

/**
 * Makes a claim. It is kept until it has been answered, as the answer says
 * which of its tasks it is about. One that is sent again with the same ID
 * starts nothing again: one that was accepted is accepted again, and one that
 * was refused is decided again.
 * @param s    the stream
 * @param ask  the call
 * @param a    set to what to answer
 */
static void claim(at_api_stream *s, at_ask *ask, at_call_answer *a) {
    at_buf b       = { 0 };
    ask->claim.seq = claim_number(ask->id);
    if (!ask->claim.seq) {
        refuse(a, 400, "invalid", "the ID of a claim is a number above 0, new for each claim of this instance");
        return;
    }

    if (at_encode_claim(&b, &ask->claim) != AT_OK || b.len > AT_MAX_RECORD) {
        refuse(a, 400, "invalid", "the claim is too large");
    } else if (!at_events_claim_sent(s, &b, ask->claim.seq)) {
        refuse(a, 429, "too_many", "too many claims wait for an answer");
    } else {
        hand_on(s, AT_MSG_CLAIM, ask->claim.seq, &b, a);
    }
    at_buf_free(&b);
}

/**
 * Stops one of the manager's tasks, or says that it has seen how one ended.
 * @param s     the stream
 * @param type  AT_MSG_TASK_STOP or AT_MSG_TASK_SEEN
 * @param task  the task's ID
 * @param a     set to what to answer
 */
static void about_task(at_api_stream *s, uint16_t type, const char *task, at_call_answer *a) {
    at_task_ref m = { s->link->api.id, task };
    at_buf      b = { 0 };
    if (at_encode_task_ref(&b, &m) == AT_OK) {
        hand_on(s, type, 0, &b, a);
    }
    at_buf_free(&b);
}

/**
 * Asks for what one of the manager's tasks has written. One at a time, as the
 * worker's answer does not say which task it is about.
 * @param s    the stream
 * @param ask  the call
 * @param a    set to what to answer
 */
static void ask_log(at_api_stream *s, const at_ask *ask, at_call_answer *a) {
    if (s->log_task[0]) {
        refuse(a, 409, "busy", "ask for the output of one task at a time");
        return;
    }

    at_log_request m = {
        { s->link->api.id, ask->text },
        ask->lines
    };
    at_buf b = { 0 };
    snprintf(s->log_task, sizeof s->log_task, "%s", ask->text);
    if (at_encode_log_request(&b, &m) == AT_OK) {
        hand_on(s, AT_MSG_LOGS, 0, &b, a);
    }
    at_buf_free(&b);

    /* The answer comes on the stream, unless it was refused. */
    if (a->code) {
        s->log_task[0] = '\0';
    }
}

/**
 * Stores the manager's document, or what it says of itself.
 * @param s     the stream
 * @param type  AT_MSG_DOCUMENT_SET or AT_MSG_STATUS_SET
 * @param ask   the call
 * @param a     set to what to answer
 */
static void store_text(at_api_stream *s, uint16_t type, const at_ask *ask, at_call_answer *a) {
    at_document m = { s->link->api.id, (const uint8_t *)ask->text, (uint32_t)ask->len };
    at_buf      b = { 0 };
    if (at_encode_document(&b, &m) == AT_OK) {
        hand_on(s, type, 0, &b, a);
    }
    at_buf_free(&b);
}

/**
 * Does what a manager asks, in a call that names its stream. The call is
 * answered with 202, and what becomes of it comes on the stream; or it is
 * refused at once.
 * @param s     the stream
 * @param body  the call, an object of JSON with one key
 * @param len   its length
 * @param a     set to what to answer
 */
void at_calls_handle(at_api_stream *s, const char *body, size_t len, at_call_answer *a) {
    at_ask ask;
    memset(a, 0, sizeof *a);
    a->status = 202;
    if (!at_ask_parse(&ask, body ? body : "", body ? len : 0)) {
        refuse(a, 400, "invalid", ask.error);
        at_ask_free(&ask);
        return;
    }

    if (ask.kind == AT_ASK_CLAIM) {
        claim(s, &ask, a);
    } else if (ask.kind == AT_ASK_STOP || ask.kind == AT_ASK_SEEN) {
        about_task(s, ask.kind == AT_ASK_STOP ? AT_MSG_TASK_STOP : AT_MSG_TASK_SEEN, ask.text, a);
    } else if (ask.kind == AT_ASK_LOG) {
        ask_log(s, &ask, a);
    } else {
        store_text(s, ask.kind == AT_ASK_DOCUMENT ? AT_MSG_DOCUMENT_SET : AT_MSG_STATUS_SET, &ask, a);
    }
    at_ask_free(&ask);
}
