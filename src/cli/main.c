/* atlas: look at the cluster, and run and stop tasks by hand. */
#include "atlas/session.h"
#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define CONNECT_MS 10000

/* A message we keep, with the memory it points to. */
typedef struct {
    at_arena     arena;
    at_node_info info;
} node;

typedef struct {
    at_arena     arena;
    at_task_info info;
} task;

static at_net    *net;
static at_client *client;
static node     **nodes;
static task     **tasks;
static size_t     nnodes, ntasks;

static enum {
    NODES,
    TASKS,
    RUN,
    STOP
} command;

static int status = 1;
static int synced;

/* run */
static at_task     spec;
static const char *on_node;
static uint64_t    seq;
/* stop */
static char        stop_owner[AT_ID_MAX + 1];
static const char *stop_id;

/**
 * Makes a random number.
 *
 * @return  the number
 */
static uint64_t random64(void) {
    uint64_t r = 0;
    if (uv_random(NULL, NULL, &r, sizeof r, 0, NULL) != 0) {
        at_die("no random numbers available");
    }
    return r;
}

/**
 * Ends the program.
 *
 * @param code  the exit status
 */
static void finish(int code) {
    status = code;
    at_net_stop(net);
}

/* ---- what the master told us ---- */

/**
 * Names a node's status.
 *
 * @param s  an at_node_status
 * @return   the name
 */
static const char *node_status_name(int s) {
    return s == AT_NODE_UP ? "up" : s == AT_NODE_DOWN ? "down"
                                                      : "lost";
}

/**
 * Remembers what the master says about a node.
 *
 * @param f  the message
 */
static void got_node(const at_frame *f) {
    node *n = at_xcalloc(1, sizeof *n);
    if (at_decode_node_info(&n->arena, f->data, f->len, &n->info) != AT_OK) {
        at_die("bad message from the master");
    }
    for (size_t i = 0; i < nnodes; i++) {
        if (strcmp(nodes[i]->info.id, n->info.id) != 0) {
            continue;
        }
        at_arena_free(&nodes[i]->arena);
        free(nodes[i]);
        nodes[i] = n;
        return;
    }
    nodes           = at_xrealloc(nodes, (nnodes + 1) * sizeof *nodes);
    nodes[nnodes++] = n;
}

/**
 * Finds a task.
 *
 * @param owner  the scheduler that owns it
 * @param id     its ID
 * @return       the task, or NULL
 */
static task *find_task(const char *owner, const char *id) {
    for (size_t i = 0; i < ntasks; i++) {
        if (!strcmp(tasks[i]->info.status.task.owner, owner) && !strcmp(tasks[i]->info.status.task.id, id)) {
            return tasks[i];
        }
    }
    return NULL;
}

/**
 * Prints the state a task is in.
 *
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
 * Remembers what the master says about a task. Ends the program if that is
 * what it was waiting for.
 *
 * @param f  the message
 */
static void got_task(const at_frame *f) {
    task *t = at_xcalloc(1, sizeof *t);
    if (at_decode_task_info(&t->arena, f->data, f->len, &t->info) != AT_OK) {
        at_die("bad message from the master");
    }
    const at_task_status *s = &t->info.status;
    size_t                i = 0;
    while (i < ntasks && (strcmp(tasks[i]->info.status.task.owner, s->task.owner) != 0 || strcmp(tasks[i]->info.status.task.id, s->task.id) != 0)) {
        i++;
    }
    if (i == ntasks) {
        tasks           = at_xrealloc(tasks, (ntasks + 1) * sizeof *tasks);
        tasks[ntasks++] = t;
    } else {
        at_arena_free(&tasks[i]->arena);
        free(tasks[i]);
        tasks[i] = t;
    }

    int mine = (command == RUN && !strcmp(s->task.owner, AT_ADMIN_OWNER) && !strcmp(s->task.id, spec.id)) || (command == STOP && !strcmp(s->task.owner, stop_owner) && !strcmp(s->task.id, stop_id));
    if (!synced || !mine) {
        return;
    }
    print_state(&t->info);
    if (command == RUN && (s->state == AT_TASK_RUNNING || at_task_final(s->state))) {
        finish(s->state == AT_TASK_FAILED || s->state == AT_TASK_LOST);
    }
    if (command == STOP && at_task_final(s->state)) {
        finish(0);
    }
}

/* ---- commands, once we know the whole state ---- */

/**
 * Prints the nodes.
 */
static void print_nodes(void) {
    printf("%-20s %-6s %-14s %15s %21s\n", "NODE", "STATUS", "PLATFORM", "CPU USED", "MEMORY USED (MiB)");
    for (size_t i = 0; i < nnodes; i++) {
        const at_node_info *n = &nodes[i]->info;
        char                platform[2 * AT_ID_MAX + 2], cpu[32], memory[48];
        snprintf(platform, sizeof platform, "%s/%s", n->os, n->arch);
        snprintf(cpu, sizeof cpu, "%.2f / %.2f", n->used.cpu_milli / 1000.0, n->total.cpu_milli / 1000.0);
        snprintf(memory, sizeof memory, "%llu / %llu", (unsigned long long)(n->used.memory >> 20),
                 (unsigned long long)(n->total.memory >> 20));
        printf("%-20s %-6s %-14s %15s %21s\n", n->id, node_status_name(n->status), platform, cpu, memory);
    }
}

/**
 * Prints the tasks.
 */
static void print_tasks(void) {
    printf("%-28s %-16s %-10s %-20s %s\n", "TASK", "NODE", "STATE", "IMAGE", "DETAIL");
    for (size_t i = 0; i < ntasks; i++) {
        const at_task_info *t = &tasks[i]->info;
        char                name[2 * AT_ID_MAX + 2], detail[AT_TEXT_MAX + 32] = "";
        snprintf(name, sizeof name, "%s/%s", t->status.task.owner, t->status.task.id);
        if (t->status.state == AT_TASK_EXITED) {
            snprintf(detail, sizeof detail, "code %d%s%s", t->status.exit_code, *t->status.message ? ", " : "", t->status.message);
        } else {
            snprintf(detail, sizeof detail, "%s", t->status.message);
        }
        printf("%-28s %-16s %-10s %-20s %s\n", name, t->node, at_task_state_name(t->status.state), t->image, detail);
    }
}

/**
 * Chooses where to run a task: the connected node with the most free memory
 * that has room for it. This is the scheduler.
 *
 * @return  the node's ID, or NULL if it fits nowhere
 */
static const char *choose_node(void) {
    const char *best = NULL;
    uint64_t    most = 0;
    for (size_t i = 0; i < nnodes; i++) {
        const at_node_info *n = &nodes[i]->info;
        if (n->status != AT_NODE_UP || n->used.cpu_milli > n->total.cpu_milli || n->used.memory > n->total.memory) {
            continue;
        }
        uint64_t free_memory = n->total.memory - n->used.memory;
        if (n->total.cpu_milli - n->used.cpu_milli < spec.resources.cpu_milli || free_memory < spec.resources.memory) {
            continue;
        }
        if (free_memory > most) {
            most = free_memory;
            best = n->id;
        }
    }
    return best;
}

/**
 * Sends the claim for the task to run.
 */
static void send_claim(void) {
    at_placement p = { on_node ? on_node : choose_node(), spec };
    if (!p.node) {
        fprintf(stderr, "no connected node has room for this task\n");
        finish(1);
        return;
    }
    seq            = random64();
    at_claim claim = { seq, &p, NULL, 1, 0 };
    at_buf   b     = { 0 };
    if (at_encode_claim(&b, &claim) != AT_OK) {
        fprintf(stderr, "the task is not valid\n");
        finish(2);
    } else {
        at_client_send(client, AT_MSG_CLAIM, seq, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the answer to our claim.
 *
 * @param f  the message
 */
static void got_result(const at_frame *f) {
    at_arena        arena = { 0 };
    at_claim_result r;
    if (command == RUN && at_decode_claim_result(&arena, f->data, f->len, &r) == AT_OK && r.seq == seq && r.code != AT_CLAIM_ACCEPTED) {
        fprintf(stderr, "claim rejected: %s\n", r.message);
        finish(1);
    }
    at_arena_free(&arena);
}

/**
 * Asks the master to stop the task.
 */
static void send_stop(void) {
    const task *t = find_task(stop_owner, stop_id);
    if (!t || at_task_final(t->info.status.state)) {
        fprintf(stderr, "%s/%s %s\n", stop_owner, stop_id, t ? "has already ended" : "does not exist");
        finish(1);
        return;
    }
    at_task_stop m = {
        { stop_owner, stop_id },
        10000
    };
    at_buf b = { 0 };
    if (at_encode_task_stop(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_TASK_STOP, 0, &b);
    }
    at_buf_free(&b);
}

/* ---- session ---- */

static uv_timer_t connect_timer;

/**
 * Called once connected: asks for the state of the cluster.
 *
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf empty = { 0 };
    uv_timer_stop(&connect_timer);
    at_client_send(c, AT_MSG_WATCH, 0, &empty);
}

/**
 * Handles a message from the master.
 *
 * @param c    the session with the master
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    switch (f->type) {
    case AT_MSG_NODE:
        got_node(f);
        break;
    case AT_MSG_TASK:
        got_task(f);
        break;
    case AT_MSG_CLAIM_RESULT:
        got_result(f);
        break;
    case AT_MSG_SYNCED:
        synced = 1;
        if (command == NODES) {
            print_nodes();
            finish(0);
        } else if (command == TASKS) {
            print_tasks();
            finish(0);
        } else if (command == RUN) {
            send_claim();
        } else {
            send_stop();
        }
        break;
    default:
        break;
    }
}

/**
 * Called when the connection to the master is lost.
 *
 * @param c       the session with the master
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    if (reason == AT_CLOSE_SHUTDOWN) {
        return;
    }
    fprintf(stderr, "lost the master; the request may or may not have taken effect\n");
    finish(1);
}

/**
 * Called when the master refuses us.
 *
 * @param c        the session with the master
 * @param code     why, an at_reject_code
 * @param message  the same in words
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    fprintf(stderr, "the master refused: %s\n", message);
    finish(1);
}

/**
 * Gives up on reaching the master.
 *
 * @param t  the timer
 */
static void on_connect_timeout(uv_timer_t *t) {
    (void)t;
    fprintf(stderr, "cannot reach the master\n");
    finish(1);
}

/* ---- arguments ---- */

/**
 * Explains the commands and exits.
 */
static void usage(void) {
    fprintf(stderr,
            "usage: atlas [--master ADDR] [--cluster NAME] COMMAND\n"
            "  nodes                      list the nodes\n"
            "  tasks                      list the tasks\n"
            "  run [options] IMAGE [ARG]...\n"
            "      --name ID              default: random\n"
            "      --node NODE            default: the one with the most free memory\n"
            "      --cpu N                default 0.1\n"
            "      --memory SIZE          default 64m\n"
            "      --port HOST:CONTAINER[/udp]\n"
            "      --env NAME=VALUE\n"
            "  stop TASK                  as shown by `atlas tasks`\n"
            "The master's address can also be set in ATLAS_MASTER.\n");
    exit(2);
}

/**
 * Adds a port to the task to run.
 *
 * @param s  the port, as HOST:CONTAINER[/udp]
 */
static void add_port(const char *s) {
    unsigned host = 0, container = 0;
    char     protocol[4] = "tcp", extra;
    int      n           = sscanf(s, "%u:%u/%3s%c", &host, &container, protocol, &extra);
    int      udp         = strcmp(protocol, "udp") == 0;
    if (n < 2 || n > 3 || !host || !container || host > 65535 || container > 65535 || (!udp && strcmp(protocol, "tcp"))) {
        usage();
    }
    spec.ports                = at_xrealloc(spec.ports, (spec.nports + 1) * sizeof *spec.ports);
    at_port p                 = { (uint16_t)host, (uint16_t)container, (uint8_t)(udp ? AT_UDP : AT_TCP) };
    spec.ports[spec.nports++] = p;
}

/**
 * Reads the options of the run command.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @param i     the first one
 */
static void parse_run(int argc, char **argv, int i) {
    static char name[AT_ID_MAX + 1];
    snprintf(name, sizeof name, "t-%08x", (unsigned)(random64() & 0xffffffffu));
    spec.id                  = name;
    spec.resources.cpu_milli = 100;
    spec.resources.memory    = 64u << 20;
    for (; i < argc && argv[i][0] == '-'; i += 2) {
        if (i + 1 >= argc) {
            usage();
        }
        const char *a = argv[i], *v = argv[i + 1];
        if (strcmp(a, "--name") == 0 && at_id_valid(v)) {
            spec.id = v;
        } else if (strcmp(a, "--node") == 0 && at_id_valid(v)) {
            on_node = v;
        } else if (strcmp(a, "--cpu") == 0 && at_parse_cpu(v)) {
            spec.resources.cpu_milli = at_parse_cpu(v);
        } else if (strcmp(a, "--memory") == 0 && at_parse_memory(v) >= AT_MIN_MEMORY) {
            spec.resources.memory = at_parse_memory(v);
        } else if (strcmp(a, "--port") == 0) {
            add_port(v);
        } else if (strcmp(a, "--env") == 0 && strchr(v, '=')) {
            spec.env              = at_xrealloc(spec.env, (spec.nenv + 1) * sizeof *spec.env);
            spec.env[spec.nenv++] = v;
        } else {
            usage();
        }
    }
    if (i >= argc) {
        usage();
    }
    spec.image = argv[i++];
    spec.args  = (const char **)(argv + i);
    spec.nargs = (uint32_t)(argc - i);
}

/**
 * Runs a command.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int main(int argc, char **argv) {
    const char *master = getenv("ATLAS_MASTER"), *cluster = "atlas";
    if (!master) {
        master = "127.0.0.1:7400";
    }
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (strcmp(argv[i], "--master") == 0) {
            master = argv[i + 1];
        } else if (strcmp(argv[i], "--cluster") == 0) {
            cluster = argv[i + 1];
        } else {
            usage();
        }
    }
    if (i >= argc) {
        usage();
    }
    const char *name = argv[i++];
    if (strcmp(name, "nodes") == 0 && i == argc) {
        command = NODES;
    } else if (strcmp(name, "tasks") == 0 && i == argc) {
        command = TASKS;
    } else if (strcmp(name, "run") == 0) {
        command = RUN;
        parse_run(argc, argv, i);
    } else if (strcmp(name, "stop") == 0 && i + 1 == argc) {
        command           = STOP;
        const char *slash = strchr(argv[i], '/');
        if (!slash || (size_t)(slash - argv[i]) > AT_ID_MAX) {
            usage();
        }
        memcpy(stop_owner, argv[i], (size_t)(slash - argv[i]));
        stop_id = slash + 1;
    } else {
        usage();
    }

    net = at_net_create(NULL);
    if (!net) {
        at_die("cannot create the event loop");
    }
    char id[32];
    snprintf(id, sizeof id, "cli-%016llx", (unsigned long long)random64());
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };
    at_client_options               o        = { &master, 1, cluster, id, AT_ROLE_ADMIN, 0 };
    client                                   = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("the master address or cluster name is not valid");
    }
    uv_timer_init(at_net_loop(net), &connect_timer);
    uv_timer_start(&connect_timer, on_connect_timeout, CONNECT_MS, 0);
    at_net_run(net);

    uv_close((uv_handle_t *)&connect_timer, NULL);
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
    for (size_t k = 0; k < nnodes; k++) {
        at_arena_free(&nodes[k]->arena);
        free(nodes[k]);
    }
    for (size_t k = 0; k < ntasks; k++) {
        at_arena_free(&tasks[k]->arena);
        free(tasks[k]);
    }
    free(nodes);
    free(tasks);
    free(spec.ports);
    free(spec.env);
    return status;
}
