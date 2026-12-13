#include "cli/commands/tail.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char          *wanted; /* a task, OWNER/ID or ID, or a service */
static uint32_t             lines = 100;
static const at_view_task **tasks;
static size_t               ntasks, next;
static int                  failed; /* a node had no output for a task */

/**
 * Asks for the output of the next task, or finishes.
 */
static void ask_next(void) {
    if (next == ntasks) {
        at_admin_finish(failed);
        return;
    }

    /* A heading for each, if there are several. */
    const at_task_info *t = &tasks[next++]->info;
    if (ntasks > 1) {
        printf("%s==> %s/%s on %s <==\n", next > 1 ? "\n" : "", t->status.task.owner, t->status.task.id, t->node);
    }

    at_log_request m = { t->status.task, lines };
    at_buf         b = { 0 };
    if (at_encode_log_request(&b, &m) == AT_OK) {
        at_client_send(at_admin_client(), AT_MSG_LOGS, 1, &b);
    }
    at_buf_free(&b);
    at_admin_deadline(AT_ADMIN_CONNECT_MS, "no answer from its node");
}

/**
 * Prints the output of a task, and goes on with the next.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_log(const at_frame *f) {
    at_arena     arena = { 0 };
    at_log_lines m;
    if (f->type != AT_MSG_LOG) {
        return 0;
    }
    if (at_decode_log_lines(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    /* Without output for one, go on with the others. */
    at_admin_no_deadline();
    if (m.ok) {
        fwrite(m.data, 1, m.len, stdout);
    } else {
        fprintf(stderr, "no output: %.*s\n", (int)m.len, (const char *)m.data);
        failed = 1;
    }

    fflush(stdout);
    at_arena_free(&arena);
    ask_next();
    return 1;
}

/**
 * Checks whether a task is meant by the name that was given: its own, or that
 * of its service.
 * @param t  the task
 * @return   nonzero if it is
 */
static int is_wanted(const at_task_info *t) {
    char full[2 * AT_ID_MAX + 2];
    snprintf(full, sizeof full, "%s/%s", t->status.task.owner, t->status.task.id);
    return strcmp(full, wanted) == 0 || strcmp(t->status.task.id, wanted) == 0 || strcmp(t->group, wanted) == 0;
}

/**
 * Finds the tasks whose output is wanted, once the view is complete, and
 * starts asking for it: all that have not ended, or else the one that ended
 * last.
 */
static void start(void) {
    const at_view      *view  = at_admin_view();
    const at_view_task *ended = NULL;
    tasks                     = at_xcalloc(view->ntasks + 1, sizeof *tasks);

    for (size_t i = 0; i < view->ntasks; i++) {
        const at_view_task *t = view->tasks[i];
        if (!is_wanted(&t->info)) {
            continue;
        }
        if (at_task_final(t->info.status.state)) {
            ended = t;
            continue;
        }
        tasks[ntasks++] = t;
    }

    if (!ntasks && ended) {
        tasks[ntasks++] = ended;
    }
    if (!ntasks) {
        fprintf(stderr, "there is no task or service %s that runs or has run lately\n", wanted);
        at_admin_finish(1);
        return;
    }
    ask_next();
}

/**
 * Frees the list of tasks.
 */
static void done(void) {
    free(tasks);
}

static const at_command logs = { .ready = at_admin_watch, .synced = start, .message = got_log, .done = done };

/**
 * Reads atlas logs [--lines N] NAME.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not this one, or its arguments
 *              are not right
 */
const at_command *at_tail_parse(int argc, char **argv) {
    if (strcmp(argv[0], "logs") != 0) {
        return NULL;
    }

    if (argc == 3 && strcmp(argv[1], "--lines") == 0) {
        int n = atoi(argv[2]);
        if (n < 1 || n > AT_MAX_LOG_LINES) {
            at_misuse(AT_HELP, "--lines must be from 1 to %d", AT_MAX_LOG_LINES);
        }
        lines = (uint32_t)n;
        argc -= 2;
        argv += 2;
    }

    wanted = argv[argc];
    return argc == 1 ? &logs : NULL;
}
