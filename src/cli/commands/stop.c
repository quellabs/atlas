#include "cli/commands/stop.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

static char        stop_owner[AT_ID_MAX + 1];
static const char *stop_id;

/**
 * Prints the state a task is in, as atlas stop and atlas execute tell it.
 * @param t  the task
 */
void at_stop_print(const at_task_info *t) {
    printf("%s/%s on %s: %s", t->status.task.owner, t->status.task.id, t->node, at_task_state_name(t->status.state));
    if (t->status.state == AT_TASK_EXITED) {
        printf(" with code %d", t->status.exit_code);
    }
    if (t->status.message && *t->status.message) {
        printf(" (%s)", t->status.message);
    }
    printf("\n");
    fflush(stdout);
}

/**
 * Asks the master to stop the task, once the view is complete.
 */
static void send_stop(void) {
    const at_view_task *t = at_view_find_task(at_admin_view(), stop_owner, stop_id);
    if (!t || at_task_final(t->info.status.state)) {
        fprintf(stderr, "%s/%s %s\n", stop_owner, stop_id, t ? "has already ended" : "does not exist");
        at_admin_finish(1);
        return;
    }

    at_task_ref m = { stop_owner, stop_id };
    at_buf      b = { 0 };
    if (at_encode_task_ref(&b, &m) == AT_OK) {
        at_client_send(at_admin_client(), AT_MSG_TASK_STOP, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Ends the program once the task to stop has ended.
 * @param t  what the master says about a task
 */
static void got_stop(const at_view_task *t) {
    const at_task_status *s = &t->info.status;
    if (strcmp(s->task.owner, stop_owner) != 0 || strcmp(s->task.id, stop_id) != 0 || !at_task_final(s->state)) {
        return;
    }
    at_stop_print(&t->info);
    at_admin_finish(0);
}

static const at_command stop = { .ready = at_admin_watch, .synced = send_stop, .task = got_stop };

/**
 * Reads atlas stop.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is another one, or its arguments
 *              are not right
 */
const at_command *at_stop_parse(int argc, char **argv) {
    if (strcmp(argv[0], "stop") != 0 || argc != 1) {
        return NULL;
    }

    /* The task, as OWNER/ID. */
    const char *slash = strchr(argv[1], '/');
    if (!slash || (size_t)(slash - argv[1]) > AT_ID_MAX) {
        at_misuse("atlas tasks", "\"%s\" is not a task: write OWNER/ID, such as cli/x-0123456789abcdef", argv[1]);
    }
    memcpy(stop_owner, argv[1], (size_t)(slash - argv[1]));
    stop_id = slash + 1;
    return &stop;
}
