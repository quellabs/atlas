/* A peer of the end-to-end test, which opens a session with a master as a
 * given role and sends it one claim, to see whether the role may send it.
 *
 *   e2e-session ADDR TLS ROLE ID KIND NODE IMAGE TASK
 *
 * TLS is the folder with its certificate, ROLE admin or manager, ID the name
 * it gives in HELLO. KIND is claim (AT_MSG_CLAIM, what managers send) or
 * execute (AT_MSG_EXECUTE, what admins send); both carry the same task, which
 * runs true. It prints one line: "answer: accepted", "answer: refused CODE
 * MESSAGE", "refused: MESSAGE" when the master ends the session, or "no
 * answer". The task, if accepted, belongs to cli.
 */
#include "atlas/msg.h"
#include "atlas/session.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>
#include <uv.h>

#define WAIT_MS 10000

static at_net     *net;
static uv_timer_t  timer;
static at_task     task;
static const char *node;
static uint16_t    kind;
static const char *args[] = { "true" };

/**
 * Prints the outcome, and ends.
 * @param line  what to print
 */
static void finish(const char *line) {
    printf("%s\n", line);
    fflush(stdout);
    at_net_stop(net);
}

/**
 * Encodes the claim in the form that its kind takes.
 * @param b  set to the payload
 * @return   AT_OK or an error
 */
static int encode(at_buf *b) {
    at_placement placement = { node, task };
    if (kind == AT_MSG_EXECUTE) {
        at_execute m = { 1, placement };
        return at_encode_execute(b, &m);
    }

    at_claim m = { 1, &placement, NULL, 1, 0 };
    return at_encode_claim(b, &m);
}

/**
 * Sends the claim once the master has let us in.
 * @param c    the session
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode(&b) != AT_OK || at_client_send(c, kind, 1, &b) != AT_OK) {
        finish("cannot send the claim");
    }
    at_buf_free(&b);
}

/**
 * Prints the answer to the claim.
 * @param c    the session
 * @param f    the master's message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    if (f->type != AT_MSG_CLAIM_RESULT && f->type != AT_MSG_EXECUTE_RESULT) {
        return;
    }

    at_arena        arena = { 0 };
    at_claim_result r;
    char            line[512];
    if (at_decode_claim_result(&arena, f->data, f->len, &r) != AT_OK) {
        snprintf(line, sizeof line, "an answer that is not valid");
    } else if (r.code == AT_CLAIM_ACCEPTED) {
        snprintf(line, sizeof line, "answer: accepted");
    } else {
        snprintf(line, sizeof line, "answer: refused %u %s", (unsigned)r.code, r.message ? r.message : "");
    }
    at_arena_free(&arena);
    finish(line);
}

/**
 * Says that the connection is gone; the session tries again by itself.
 * @param c       the session
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    fprintf(stderr, "the connection is gone (%s); trying again\n", at_close_reason_name(reason));
    (void)c;
    (void)ctx;
}

/**
 * Prints why the master ended the session for good.
 * @param c        the session
 * @param code     an at_reject_code
 * @param message  why
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    char line[512];
    (void)c;
    (void)code;
    (void)ctx;
    snprintf(line, sizeof line, "refused: %s", message ? message : "");
    finish(line);
}

/**
 * Gives up when no answer comes.
 * @param t  the timer
 */
static void on_timeout(uv_timer_t *t) {
    (void)t;
    finish("no answer");
}

/**
 * Opens the session and sends the claim.
 * @param argc  the number of arguments
 * @param argv  the arguments, as at the top
 * @return      0, or 2 if they are wrong
 */
int main(int argc, char **argv) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal, NULL };
    if (argc != 9 || (strcmp(argv[3], "admin") != 0 && strcmp(argv[3], "manager") != 0) || (strcmp(argv[5], "claim") != 0 && strcmp(argv[5], "execute") != 0)) {
        fprintf(stderr, "usage: e2e-session ADDR TLS admin|manager ID claim|execute NODE IMAGE TASK\n");
        return 2;
    }

    /* The task runs true, with the least that a task takes. */
    node                     = argv[6];
    kind                     = strcmp(argv[5], "claim") == 0 ? AT_MSG_CLAIM : AT_MSG_EXECUTE;
    task.id                  = argv[8];
    task.group               = "";
    task.image               = argv[7];
    task.resources.cpu_milli = 100;
    task.resources.memory    = 16u << 20;
    task.args                = args;
    task.nargs               = 1;

    /* Only one master, tried once a second at most, until the time is up. */
    const char *masters[] = { argv[1] };
    net                   = at_open_net(argv[2]);
    at_client_options o   = { .masters = masters, .nmasters = 1, .id = argv[4], .role = strcmp(argv[3], "admin") == 0 ? AT_ROLE_ADMIN : AT_ROLE_MANAGER, .max_backoff_ms = 1000 };
    at_client        *c   = at_client_start(net, &o, &handlers, NULL);
    if (!c) {
        fprintf(stderr, "cannot start a session with %s\n", argv[1]);
        return 2;
    }

    uv_timer_init(at_net_loop(net), &timer);
    uv_timer_start(&timer, on_timeout, WAIT_MS, 0);
    at_net_run(net);
    at_client_free(c);
    return 0;
}
