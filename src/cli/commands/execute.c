#include "cli/commands/execute.h"

#include "atlas/state.h"
#include "cli/commands/execution.h"
#include "cli/commands/stop.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

static at_execution_options options;
static at_task              spec;
static const char          *args[3];
static char                 id[AT_ID_MAX + 1];

/* The claim: the one that waits for an answer, or was accepted. */
static char     node[AT_ID_MAX + 1];
static uint64_t seq; /* 0: none was sent */
static int      answered, accepted, tries;

/**
 * Follows the task, and ends with its status once it has ended.
 * @param t  what the master says about it
 */
static void follow(const at_task_info *t) {
    accepted = 1;
    at_stop_print(t);
    if (at_task_final(t->status.state)) {
        at_admin_finish(at_execution_status(&t->status));
    }
}

/**
 * Sends the claim as it is: again after a lost connection, that does no
 * harm, as the master accepts the same claim only once.
 */
static void send_execute(void) {
    at_execute m = {
        seq, { node, spec }
    };
    at_buf b = { 0 };
    if (at_encode_execute(&b, &m) == AT_OK) {
        at_client_send(at_admin_client(), AT_MSG_EXECUTE, seq, &b);
    } else {
        fprintf(stderr, "the task is not valid\n");
        at_admin_finish(2);
    }
    at_buf_free(&b);
}

/**
 * Chooses a node, and claims a place there with a claim of a new number.
 */
static void claim(void) {
    const char *best = at_execution_choose(at_admin_view(), &spec);
    if (!best) {
        char why[AT_ID_MAX + 64];
        at_execution_why_not(at_admin_view(), &spec, why, sizeof why);
        fprintf(stderr, "%s\n", why);
        at_admin_finish(1);
        return;
    }

    /* The view that it came from may go. */
    snprintf(node, sizeof node, "%s", best);
    seq      = at_random64() | 1;
    answered = 0;
    tries++;
    send_execute();
}

/**
 * Continues once the view is complete: follows the task if it is there, and
 * claims a place for it if it never was.
 */
static void proceed(void) {
    const at_view_task *t = at_view_find_task(at_admin_view(), AT_ADMIN_OWNER, id);
    if (t) {
        follow(&t->info);
        return;
    }
    if (accepted) {
        fprintf(stderr, "the master has forgotten %s/%s, so what became of it is not known\n", AT_ADMIN_OWNER, id);
        at_admin_finish(1);
        return;
    }

    /* A claim without an answer may have been decided: the same one again. */
    if (seq && !answered) {
        send_execute();
        return;
    }
    claim();
}

/**
 * Follows what the master says about the task.
 * @param t  a task
 */
static void got_task(const at_view_task *t) {
    const at_task_status *s = &t->info.status;
    if (strcmp(s->task.owner, AT_ADMIN_OWNER) == 0 && strcmp(s->task.id, id) == 0) {
        follow(&t->info);
    }
}

/**
 * Handles a claim that was rejected: one that lost against what the view did
 * not show yet is made again; any other answer is final.
 * @param r  the answer
 */
static void rejected(const at_claim_result *r) {
    if (at_execution_retry(r->code) && tries < AT_EXECUTION_TRIES) {
        claim();
        return;
    }

    fprintf(stderr, "claim rejected: %s\n", r->message);
    at_admin_finish(1);
}

/**
 * Handles the answer to the claim.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_result(const at_frame *f) {
    at_arena        arena = { 0 };
    at_claim_result r;
    if (f->type != AT_MSG_EXECUTE_RESULT) {
        return 0;
    }

    /* What becomes of an accepted one comes as tasks. */
    if (at_decode_claim_result(&arena, f->data, f->len, &r) == AT_OK && r.seq == seq && !answered) {
        answered = 1;
        accepted = r.code == AT_CLAIM_ACCEPTED;
        if (!accepted) {
            rejected(&r);
        }
    }
    at_arena_free(&arena);
    return 1;
}

/**
 * Tells what to do when the connection is lost: once the task may have been
 * started, the next master knows how it is going.
 * @return  an at_admin_lost
 */
static int execute_lost(void) {
    return seq ? AT_ADMIN_RECONNECT : AT_ADMIN_GIVE_UP;
}

static const at_command execute = { .ready = at_admin_watch, .synced = proceed, .task = got_task, .message = got_result, .lost = execute_lost };

/**
 * Reads atlas execute.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is another one
 */
const at_command *at_execute_parse(int argc, char **argv) {
    char why[256];
    if (strcmp(argv[0], "execute") != 0) {
        return NULL;
    }
    if (!at_execution_parse(argc + 1, argv, &options, why, sizeof why)) {
        at_misuse(AT_HELP, "%s", why);
    }

    at_execution_new_id(id);
    at_execution_task(&options, id, args, &spec);
    return &execute;
}
