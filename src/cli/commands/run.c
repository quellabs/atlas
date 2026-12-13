#include "cli/commands/run.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* run */
static at_task     spec;
static const char *on_node;
static uint64_t    seq;
static int         until_end; /* wait until it has ended */
static int         accepted;

/* stop */
static char        stop_owner[AT_ID_MAX + 1];
static const char *stop_id;

/**
 * Prints the state a task is in.
 * @param t  the task
 */
static void print_state(const at_task_info *t) {
    printf("%s/%s on %s: %s", t->status.task.owner, t->status.task.id, t->node, at_task_state_name(t->status.state));
    if (t->status.state == AT_TASK_EXITED) {
        printf(" with code %d", t->status.exit_code);
    }
    if (*t->status.message) {
        printf(" (%s)", t->status.message);
    }
    printf("\n");
    fflush(stdout);
}

/**
 * Ends the program once the task to run has got where it was to go: it has
 * ended, or it runs when we need not wait for its end.
 * @param t  the task
 */
static void check_run(const at_task_info *t) {
    const at_task_status *s = &t->status;
    print_state(t);

    if (s->state == AT_TASK_EXITED) {
        at_admin_finish(until_end ? s->exit_code : 0);
        return;
    }
    if (at_task_final(s->state)) {
        at_admin_finish(1);
        return;
    }
    if (s->state == AT_TASK_RUNNING && !until_end) {
        at_admin_finish(0);
    }
}

/**
 * Follows what the master says about the task that we run.
 * @param t  the task
 */
static void got_run(const at_view_task *t) {
    const at_task_status *s = &t->info.status;
    if (strcmp(s->task.owner, AT_ADMIN_OWNER) == 0 && strcmp(s->task.id, spec.id) == 0) {
        accepted = 1;
        check_run(&t->info);
    }
}

/**
 * Chooses where to run a task: the connected node with the most free memory
 * that has room for it. This is the supervisor.
 * @return  the node's ID, or NULL if it fits nowhere
 */
static const char *choose_node(void) {
    const at_view *view = at_admin_view();
    const char    *best = NULL;
    uint64_t       most = 0;

    for (size_t i = 0; i < view->nnodes; i++) {
        const at_node_info *n           = &view->nodes[i]->info;
        uint64_t            free_memory = n->total.memory - n->used.memory;
        if (at_view_fits(view->nodes[i], &spec) && free_memory > most) {
            most = free_memory;
            best = n->id;
        }
    }
    return best;
}

/**
 * Sends the claim for the task to run. Sending it again after a lost
 * connection does no harm: it is the same claim, for the same task.
 */
static void send_claim(void) {
    static char chosen[AT_ID_MAX + 1];
    const char *node = on_node || seq ? on_node : choose_node();
    if (!node) {
        fprintf(stderr, "no connected node has room for this task, and the volumes and free ports it needs\n");
        at_admin_finish(1);
        return;
    }

    /* Kept here: the view it came from may go. */
    if (node != chosen) {
        snprintf(chosen, sizeof chosen, "%s", node);
        on_node = chosen;
    }

    /* The sequence number is chosen once, so that every send is the same
     * claim. */
    at_placement p = { chosen, spec };
    seq            = seq ? seq : at_random64() | 1;
    at_claim claim = { seq, &p, NULL, 1, 0 };

    at_buf b = { 0 };
    if (at_encode_claim(&b, &claim) == AT_OK) {
        at_client_send(at_admin_client(), AT_MSG_CLAIM, seq, &b);
    } else {
        fprintf(stderr, "the task is not valid\n");
        at_admin_finish(2);
    }
    at_buf_free(&b);
}

/**
 * Continues once the view is complete. If the task is there already, we were
 * disconnected; it must not run twice.
 */
static void run_task(void) {
    const at_view_task *t = at_view_find_task(at_admin_view(), AT_ADMIN_OWNER, spec.id);
    if (t && seq) {
        accepted = 1;
        check_run(&t->info);
        return;
    }

    if (accepted) {
        fprintf(stderr, "the master has forgotten the task, so what became of it is not known\n");
        at_admin_finish(1);
        return;
    }
    send_claim();
}

/**
 * Handles the answer to our claim.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_result(const at_frame *f) {
    at_arena        arena = { 0 };
    at_claim_result r;
    if (f->type != AT_MSG_CLAIM_RESULT) {
        return 0;
    }

    if (at_decode_claim_result(&arena, f->data, f->len, &r) == AT_OK && r.seq == seq) {
        accepted = r.code == AT_CLAIM_ACCEPTED;
        if (!accepted) {
            fprintf(stderr, "claim rejected: %s\n", r.message);
            at_admin_finish(1);
        }
    }
    at_arena_free(&arena);
    return 1;
}

/**
 * Tells what to do when the connection is lost: a task that we wait for may
 * take long, and the next master knows how it is going.
 * @return  an at_admin_lost
 */
static int run_lost(void) {
    return until_end && seq ? AT_ADMIN_RECONNECT : AT_ADMIN_GIVE_UP;
}

/**
 * Frees the description of the task.
 */
static void run_done(void) {
    free(spec.ports);
    at_mounts_free(spec.mounts, spec.nmounts);
    free(spec.env);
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
    print_state(&t->info);
    at_admin_finish(0);
}

static const at_command run  = { .ready = at_admin_watch, .synced = run_task, .task = got_run, .message = got_result, .lost = run_lost, .done = run_done };
static const at_command stop = { .ready = at_admin_watch, .synced = send_stop, .task = got_stop };

/**
 * Adds a port to the task to run.
 * @param s  the port, as HOST:CONTAINER[/udp]
 */
static void add_port(const char *s) {
    at_port p;
    if (!at_parse_port(s, &p)) {
        at_misuse(AT_HELP, "\"%s\" is not a port: write HOST:CONTAINER, such as 8080:80", s);
    }
    spec.ports                = at_xrealloc(spec.ports, (spec.nports + 1) * sizeof *spec.ports);
    spec.ports[spec.nports++] = p;
}

/**
 * Adds a mount to the task to run.
 * @param s  the mount, as VOLUME:PATH[:ro]
 */
static void add_mount(const char *s) {
    spec.mounts = at_xrealloc(spec.mounts, (spec.nmounts + 1) * sizeof *spec.mounts);
    if (!at_parse_mount(s, &spec.mounts[spec.nmounts])) {
        at_misuse(AT_HELP, "\"%s\" is not a mount: write VOLUME:PATH, such as data:/app/data", s);
    }
    spec.nmounts++;
}

/**
 * Handles an option of the run command about what the task gets.
 * @param a  the option
 * @param v  its value
 * @return   nonzero if it was one
 */
static int resource_option(const char *a, const char *v) {
    if (strcmp(a, "--cpu") == 0 && at_parse_cpu(v)) {
        spec.resources.cpu_milli = at_parse_cpu(v);
        return 1;
    }
    if (strcmp(a, "--memory") == 0 && at_parse_memory(v) >= AT_MIN_MEMORY) {
        spec.resources.memory = at_parse_memory(v);
        return 1;
    }

    if (strcmp(a, "--port") == 0) {
        add_port(v);
        return 1;
    }
    if (strcmp(a, "--mount") == 0) {
        add_mount(v);
        return 1;
    }
    return 0;
}

static const char *const run_options[] = { "--name", "--node", "--cpu", "--memory", "--port", "--mount", "--stop-timeout", "--env", NULL };

/**
 * Handles an option of the run command that has a value, and exits if it is
 * not valid.
 * @param a  the option
 * @param v  its value
 */
static void run_option(const char *a, const char *v) {
    if (strcmp(a, "--name") == 0 && at_id_valid(v)) {
        spec.id = v;
        return;
    }
    if (strcmp(a, "--node") == 0 && at_id_valid(v)) {
        on_node = v;
        return;
    }

    if (strcmp(a, "--stop-timeout") == 0 && atoi(v) > 0 && atoi(v) <= (int)(AT_MAX_STOP_MS / 1000)) {
        spec.stop_ms = (uint32_t)atoi(v) * 1000;
        return;
    }
    if (strcmp(a, "--env") == 0 && strchr(v, '=')) {
        spec.env              = at_xrealloc(spec.env, (spec.nenv + 1) * sizeof *spec.env);
        spec.env[spec.nenv++] = v;
        return;
    }

    if (!resource_option(a, v)) {
        at_bad_option(AT_HELP, run_options, a, v);
    }
}

/**
 * Reads the options of the run command, then the image and its arguments.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @param i     the first one
 */
static void parse_run(int argc, char **argv, int i) {
    static char name[AT_ID_MAX + 1];
    snprintf(name, sizeof name, "t-%08x", (unsigned)(at_random64() & 0xffffffffu));
    spec.id                  = name;
    spec.resources.cpu_milli = 100;
    spec.resources.memory    = 64u << 20;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--wait") == 0) {
            until_end = 1;
            i++;
            continue;
        }

        if (i + 1 >= argc) {
            at_bad_option(AT_HELP, run_options, argv[i], NULL);
        }
        run_option(argv[i], argv[i + 1]);
        i += 2;
    }

    /* Then the image; what follows it are its arguments. */
    if (i >= argc) {
        at_misuse(AT_HELP, "atlas run needs an image, such as nginx:1.29");
    }
    spec.image = argv[i++];
    spec.args  = (const char **)(argv + i);
    spec.nargs = (uint32_t)(argc - i);
}

/**
 * Reads the argument of the stop command.
 * @param name  the task, as OWNER/ID
 */
static void parse_stop(const char *name) {
    const char *slash = strchr(name, '/');
    if (!slash || (size_t)(slash - name) > AT_ID_MAX) {
        at_misuse("atlas tasks", "\"%s\" is not a task: write OWNER/ID, such as cli/hello", name);
    }
    memcpy(stop_owner, name, (size_t)(slash - name));
    stop_id = slash + 1;
}

/**
 * Reads atlas run or atlas stop.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_run_parse(int argc, char **argv) {
    if (strcmp(argv[0], "run") == 0) {
        parse_run(argc + 1, argv, 1);
        return &run;
    }
    if (strcmp(argv[0], "stop") == 0 && argc == 1) {
        parse_stop(argv[1]);
        return &stop;
    }
    return NULL;
}
