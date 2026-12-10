/* atlas: look at the cluster, and run and stop tasks by hand. The parts that
 * keep running start here too. */
#include "atlas/session.h"
#include "atlas/state.h"
#include "cli/cert.h"
#include "cli/programs.h"
#include "core/util.h"
#include "core/view.h"
#include "services/spec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define CONNECT_MS     10000
#define MAX_BACKOFF_MS 1000

static at_net    *net;
static at_client *client;
static at_view    view;

static enum {
    NODES,
    TASKS,
    RUN,
    STOP,
    MASTERS,
    CHANGE_MASTERS,
    DEPLOY,
    SERVICES
} command;

static int status = 1;
static int synced;

/* run */
static at_task     spec;
static const char *on_node;
static uint64_t    seq;
static int         until_end; /* wait until it has ended */
static int         accepted;
/* stop */
static char        stop_owner[AT_ID_MAX + 1];
static const char *stop_id;
/* masters add, masters remove */
static at_master_change change;
/* deploy, services */
static at_document document;
static size_t      nservices;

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
 * Ends the program if that is what it was waiting for: the task to run, or to
 * stop, has got there.
 *
 * @param t  the task
 */
static void check_task(const at_task_info *t) {
    const at_task_status *s     = &t->status;
    int                   ended = at_task_final(s->state);
    if (command == STOP && !ended) {
        return;
    }
    print_state(t);
    if (command == STOP) {
        finish(0);
    } else if (s->state == AT_TASK_EXITED) {
        finish(until_end ? s->exit_code : 0);
    } else if (ended) {
        finish(1);
    } else if (s->state == AT_TASK_RUNNING && !until_end) {
        finish(0);
    }
}

/**
 * Remembers what the master says about a task, and checks whether it is what
 * we were waiting for.
 *
 * @param f  the message
 */
static void got_task(const at_frame *f) {
    const at_view_task *t = at_view_got_task(&view, f);
    if (!t) {
        at_die("bad message from the master");
    }

    const at_task_status *s    = &t->info.status;
    int                   mine = (command == RUN && !strcmp(s->task.owner, AT_ADMIN_OWNER) && !strcmp(s->task.id, spec.id)) || (command == STOP && !strcmp(s->task.owner, stop_owner) && !strcmp(s->task.id, stop_id));
    if (synced && mine) {
        accepted = 1;
        check_task(&t->info);
    }
}

/* ---- commands, once we know the whole state ---- */

/**
 * Prints the nodes.
 */
static void print_nodes(void) {
    printf("%-20s %-6s %-14s %15s %21s  %s\n", "NODE", "STATUS", "PLATFORM", "CPU USED", "MEMORY USED (MiB)", "VOLUMES");
    for (size_t i = 0; i < view.nnodes; i++) {
        const at_node_info *n = &view.nodes[i]->info;
        char                platform[2 * AT_ID_MAX + 2], cpu[32], memory[48];
        snprintf(platform, sizeof platform, "%s/%s", n->os, n->arch);
        snprintf(cpu, sizeof cpu, "%.2f / %.2f", n->used.cpu_milli / 1000.0, n->total.cpu_milli / 1000.0);
        snprintf(memory, sizeof memory, "%llu / %llu", (unsigned long long)(n->used.memory >> 20),
                 (unsigned long long)(n->total.memory >> 20));
        printf("%-20s %-6s %-14s %15s %21s ", n->id, node_status_name(n->status), platform, cpu, memory);
        for (uint32_t k = 0; k < n->nvolumes; k++) {
            printf(" %s", n->volumes[k]);
        }
        printf("\n");
    }
}

/**
 * Prints the tasks.
 */
static void print_tasks(void) {
    printf("%-36s %-16s %-10s %-20s %s\n", "TASK", "NODE", "STATE", "IMAGE", "DETAIL");
    for (size_t i = 0; i < view.ntasks; i++) {
        const at_task_info *t = &view.tasks[i]->info;
        char                name[2 * AT_ID_MAX + 2], detail[AT_TEXT_MAX + 32] = "";
        snprintf(name, sizeof name, "%s/%s", t->status.task.owner, t->status.task.id);
        if (t->status.state == AT_TASK_EXITED) {
            snprintf(detail, sizeof detail, "code %d%s%s", t->status.exit_code, *t->status.message ? ", " : "", t->status.message);
        } else {
            snprintf(detail, sizeof detail, "%s", t->status.message);
        }
        const char *state = t->stopping && !at_task_final(t->status.state) ? "stopping" : at_task_state_name(t->status.state);
        printf("%-36s %-16s %-10s %-20s %s\n", name, t->node, state, t->image, detail);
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
    for (size_t i = 0; i < view.nnodes; i++) {
        const at_node_info *n           = &view.nodes[i]->info;
        uint64_t            free_memory = n->total.memory - n->used.memory;
        if (at_view_fits(view.nodes[i], &spec) && free_memory > most) {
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
        fprintf(stderr, "no connected node has room for this task, and the volumes it needs\n");
        finish(1);
        return;
    }
    if (node != chosen) {
        snprintf(chosen, sizeof chosen, "%s", node);
        on_node = chosen; /* the view it came from may go */
    }
    at_placement p = { chosen, spec };
    seq            = seq ? seq : at_random64() | 1;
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
    if (command == RUN && at_decode_claim_result(&arena, f->data, f->len, &r) == AT_OK && r.seq == seq) {
        accepted = r.code == AT_CLAIM_ACCEPTED;
        if (!accepted) {
            fprintf(stderr, "claim rejected: %s\n", r.message);
            finish(1);
        }
    }
    at_arena_free(&arena);
}

/**
 * Asks the master to stop the task.
 */
static void send_stop(void) {
    const at_view_task *t = at_view_find_task(&view, stop_owner, stop_id);
    if (!t || at_task_final(t->info.status.state)) {
        fprintf(stderr, "%s/%s %s\n", stop_owner, stop_id, t ? "has already ended" : "does not exist");
        finish(1);
        return;
    }
    at_task_ref m = { stop_owner, stop_id };
    at_buf      b = { 0 };
    if (at_encode_task_ref(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_TASK_STOP, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Prints the masters.
 *
 * @param f  the message with the list
 */
static void print_masters(const at_frame *f) {
    at_arena       arena = { 0 };
    at_master_list list;
    if (at_decode_master_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }
    printf("%-20s %-24s %-7s %s\n", "MASTER", "ADDRESS", "STATUS", "VOTES");
    for (uint32_t i = 0; i < list.nmasters; i++) {
        const at_master *m     = &list.masters[i];
        const char      *state = m->status == AT_MASTER_LEADER ? "leader" : m->status == AT_MASTER_UP ? "up"
                                                                                                      : "down";
        printf("%-20s %-24s %-7s %s\n", m->id, m->addr, state, m->voter ? "yes" : "not yet");
    }
    at_arena_free(&arena);
    finish(0);
}

/**
 * Asks the master to add or remove a master.
 */
static void send_change(void) {
    at_buf b = { 0 };
    if (at_encode_master_change(&b, &change) == AT_OK) {
        at_client_send(client, AT_MSG_MASTER_CHANGE, 1, &b);
    } else {
        fprintf(stderr, "the ID or address is not valid\n");
        finish(2);
    }
    at_buf_free(&b);
}

/**
 * Handles the answer to that.
 *
 * @param f  the message
 */
static void got_master_result(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r;
    if (at_decode_master_result(&arena, f->data, f->len, &r) != AT_OK) {
        at_die("bad message from the master");
    }
    if (!r.ok) {
        fprintf(stderr, "refused: %s\n", r.message);
    } else if (change.add) {
        printf("%s added; it gets a vote once it has caught up\n", change.id);
    } else {
        printf("%s removed\n", change.id);
    }
    at_arena_free(&arena);
    finish(!r.ok);
}

/**
 * Sends the description of the services, or asks for it.
 */
static void send_document(void) {
    at_buf b = { 0 };
    if (at_encode_document(&b, &document) != AT_OK) {
        at_die("the scheduler's ID is not valid");
    }
    at_client_send(client, command == DEPLOY ? AT_MSG_DOCUMENT_SET : AT_MSG_DOCUMENT_GET, 1, &b);
    at_buf_free(&b);
}

/**
 * Prints the description of the services, exactly as it was deployed.
 *
 * @param f  the message with it
 */
static void print_document(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    int         some = at_decode_document(&arena, f->data, f->len, &m) == AT_OK && m.len;
    if (some) {
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        fwrite(m.data, 1, m.len, stdout);
    } else {
        fprintf(stderr, "nothing has been deployed\n");
    }
    finish(!some);
    at_arena_free(&arena);
}

/* ---- session ---- */

static uv_timer_t connect_timer;

/**
 * Called once connected: asks for what the command needs.
 *
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf empty = { 0 };
    uv_timer_stop(&connect_timer);
    if (command == CHANGE_MASTERS) {
        send_change();
    } else if (command == DEPLOY || command == SERVICES) {
        send_document();
    } else {
        at_client_send(c, command == MASTERS ? AT_MSG_MASTERS : AT_MSG_WATCH, 0, &empty);
    }
}

/**
 * Continues with a run command. If that has got a task already, we were
 * disconnected; it must not run twice.
 */
static void run_task(void) {
    const at_view_task *t = at_view_find_task(&view, AT_ADMIN_OWNER, spec.id);
    if (t && seq) {
        accepted = 1;
        check_task(&t->info);
    } else if (accepted) {
        fprintf(stderr, "the master has forgotten the task, so what became of it is not known\n");
        finish(1);
    } else {
        send_claim();
    }
}

/**
 * Carries out the command, now that we know the state of the cluster.
 */
static void on_synced(void) {
    synced = 1;
    if (command == NODES) {
        print_nodes();
        finish(0);
    } else if (command == TASKS) {
        print_tasks();
        finish(0);
    } else if (command == RUN) {
        run_task();
    } else {
        send_stop();
    }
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
        if (!at_view_got_node(&view, f)) {
            at_die("bad message from the master");
        }
        break;
    case AT_MSG_TASK:
        got_task(f);
        break;
    case AT_MSG_CLAIM_RESULT:
        got_result(f);
        break;
    case AT_MSG_SYNCED:
        on_synced();
        break;
    case AT_MSG_DOCUMENT_SET:
        printf("deployed %zu services\n", nservices);
        finish(0);
        break;
    case AT_MSG_DOCUMENT_GET:
        print_document(f);
        break;
    case AT_MSG_MASTERS:
        print_masters(f);
        break;
    case AT_MSG_MASTER_RESULT:
        got_master_result(f);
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
    if (until_end && seq) { /* it may take long; whichever master comes next knows how it is going */
        synced = 0;
        at_view_clear(&view);
        fprintf(stderr, "lost the master; reconnecting\n");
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
    fprintf(stderr, "cannot reach a master that leads\n");
    finish(1);
}

/* ---- arguments ---- */

/**
 * Explains the commands and exits.
 */
static void usage(void) {
    fprintf(stderr,
            "usage: atlas [--master ADDR]... [--cluster NAME] [--tls DIR] COMMAND\n"
            "  nodes                      list the nodes\n"
            "  tasks                      list the tasks\n"
            "  run [options] IMAGE [ARG]...\n"
            "      --name ID              default: random\n"
            "      --node NODE            default: the one with the most free memory\n"
            "      --cpu N                default 0.1\n"
            "      --memory SIZE          default 64m\n"
            "      --port HOST:CONTAINER[/udp][/local]\n"
            "                             local: only that machine can reach it\n"
            "      --mount VOLUME:PATH[:ro]\n"
            "      --stop-timeout SECS    default 10\n"
            "      --wait                 until it has ended, and exit with its code\n"
            "      --env NAME=VALUE\n"
            "  stop TASK                  as shown by `atlas tasks`\n"
            "  deploy FILE [ID]           run these services, and no others; ID is that of\n"
            "                             their scheduler, default services\n"
            "  services [ID]              print what was deployed\n"
            "  masters                    list the masters\n"
            "  masters add ID ADDR        add a master, which was started with --join\n"
            "  masters remove ID\n"
            "  cert create|issue ...      make certificates\n"
            "These keep running. Start them with --help to see their options:\n"
            "  master                     keeps the state of the cluster\n"
            "  agent                      runs containers on this machine\n"
            "  scheduler                  keeps the services running\n"
            "  dev [AGENT OPTION]...      all three, to try Atlas on one machine\n"
            "The masters' addresses can also be set in ATLAS_MASTER, separated by commas,\n"
            "and the directory with certificates in ATLAS_TLS.\n");
    exit(2);
}

/**
 * Adds a port to the task to run.
 *
 * @param s  the port, as HOST:CONTAINER[/udp]
 */
static void add_port(const char *s) {
    at_port p;
    if (!at_parse_port(s, &p)) {
        usage();
    }
    spec.ports                = at_xrealloc(spec.ports, (spec.nports + 1) * sizeof *spec.ports);
    spec.ports[spec.nports++] = p;
}

/**
 * Adds a mount to the task to run.
 *
 * @param s  the mount, as VOLUME:PATH[:ro]
 */
static void add_mount(const char *s) {
    spec.mounts = at_xrealloc(spec.mounts, (spec.nmounts + 1) * sizeof *spec.mounts);
    if (!at_parse_mount(s, &spec.mounts[spec.nmounts])) {
        usage();
    }
    spec.nmounts++;
}

/**
 * Handles an option of the run command that has a value.
 *
 * @param a  the option
 * @param v  its value
 */
static void run_option(const char *a, const char *v) {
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
    } else if (strcmp(a, "--mount") == 0) {
        add_mount(v);
    } else if (strcmp(a, "--stop-timeout") == 0 && atoi(v) > 0 && atoi(v) <= (int)(AT_MAX_STOP_MS / 1000)) {
        spec.stop_ms = (uint32_t)atoi(v) * 1000;
    } else if (strcmp(a, "--env") == 0 && strchr(v, '=')) {
        spec.env              = at_xrealloc(spec.env, (spec.nenv + 1) * sizeof *spec.env);
        spec.env[spec.nenv++] = v;
    } else {
        usage();
    }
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
    snprintf(name, sizeof name, "t-%08x", (unsigned)(at_random64() & 0xffffffffu));
    spec.id                  = name;
    spec.resources.cpu_milli = 100;
    spec.resources.memory    = 64u << 20;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--wait") == 0) {
            until_end = 1;
            i++;
        } else if (i + 1 < argc) {
            run_option(argv[i], argv[i + 1]);
            i += 2;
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

/* ---- main ---- */

static const char *masters[AT_MAX_MASTERS];
static size_t      nmasters;
static const char *cluster = "atlas", *tls_dir;

/**
 * Adds addresses of masters.
 *
 * @param list  the addresses, separated by commas
 */
static void add_masters(const char *list) {
    char *copy = at_xcalloc(1, strlen(list) + 1); /* stays for good */
    strcpy(copy, list);
    for (const char *addr = strtok(copy, ","); addr; addr = strtok(NULL, ",")) {
        if (nmasters == AT_MAX_MASTERS) {
            at_die("too many masters");
        }
        masters[nmasters++] = addr;
    }
}

/**
 * Reads the options before the command.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the index of the command
 */
static int parse_options(int argc, char **argv) {
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (strcmp(argv[i], "--master") == 0) {
            add_masters(argv[i + 1]);
        } else if (strcmp(argv[i], "--tls") == 0) {
            tls_dir = argv[i + 1];
        } else if (strcmp(argv[i], "--cluster") == 0) {
            cluster = argv[i + 1];
        } else {
            usage();
        }
    }
    if (i >= argc) {
        usage();
    }

    const char *env = getenv("ATLAS_MASTER");
    if (!nmasters && env) {
        add_masters(env);
    }
    if (!nmasters) {
        add_masters("127.0.0.1:7400");
    }
    return i;
}

/**
 * Reads the arguments of the stop command.
 *
 * @param name  the task, as OWNER/ID
 */
static void parse_stop(const char *name) {
    const char *slash = strchr(name, '/');
    if (!slash || (size_t)(slash - name) > AT_ID_MAX) {
        usage();
    }
    memcpy(stop_owner, name, (size_t)(slash - name));
    stop_id = slash + 1;
    command = STOP;
}

/**
 * Reads the services to deploy. The masters do not look at them, so mistakes
 * have to be found here.
 *
 * @param path  the file they are in
 */
static void read_services(const char *path) {
    at_services services;
    char        error[256];
    size_t      len;
    const char *text = at_read_file(path, AT_MAX_DOCUMENT, &len);
    if (!text) {
        at_die("cannot read %s, or it is too large", path);
    }
    if (!at_services_parse(&services, text, len, error, sizeof error)) {
        fprintf(stderr, "%s: %s\n", path, error);
        exit(1);
    }
    nservices     = services.n;
    document.data = (const uint8_t *)text;
    document.len  = (uint32_t)len;
    at_services_free(&services);
}

/**
 * Reads the command.
 *
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
static void parse_command(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "nodes") == 0 && argc == 0) {
        command = NODES;
    } else if (strcmp(name, "tasks") == 0 && argc == 0) {
        command = TASKS;
    } else if (strcmp(name, "masters") == 0 && argc == 0) {
        command = MASTERS;
    } else if (strcmp(name, "services") == 0 && argc <= 1) {
        command       = SERVICES;
        document.name = argc ? argv[1] : "services";
    } else if (strcmp(name, "deploy") == 0 && (argc == 1 || argc == 2)) {
        command       = DEPLOY;
        document.name = argc == 2 ? argv[2] : "services";
        read_services(argv[1]);
    } else if (strcmp(name, "run") == 0) {
        command = RUN;
        parse_run(argc + 1, argv, 1);
    } else if (strcmp(name, "stop") == 0 && argc == 1) {
        parse_stop(argv[1]);
    } else if (strcmp(name, "masters") == 0 && argc == 3 && strcmp(argv[1], "add") == 0) {
        command = CHANGE_MASTERS;
        change  = (at_master_change){ 1, argv[2], argv[3] };
    } else if (strcmp(name, "masters") == 0 && argc == 2 && strcmp(argv[1], "remove") == 0) {
        command = CHANGE_MASTERS;
        change  = (at_master_change){ 0, argv[2], "" };
    } else {
        usage();
    }
}

/**
 * Connects to the master, and runs until the command is done.
 */
static void run(void) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };

    char id[32];
    net = at_open_net(tls_dir);
    snprintf(id, sizeof id, "cli-%016llx", (unsigned long long)at_random64());
    at_client_options o = { masters, nmasters, cluster, id, AT_ROLE_ADMIN, 0, MAX_BACKOFF_MS, 0 };
    client              = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("a master's address or the cluster name is not valid; or a master is on another machine, which takes --tls");
    }

    uv_timer_init(at_net_loop(net), &connect_timer);
    uv_timer_start(&connect_timer, on_connect_timeout, CONNECT_MS, 0);
    at_net_run(net);

    uv_close((uv_handle_t *)&connect_timer, NULL);
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
}

/**
 * Runs one of the parts that keep running, if that is what is asked.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status, or -1 if it is another command
 */
static int run_part(int argc, char **argv) {
    static const struct {
        const char *name;
        int         (*run)(int argc, char **argv);
    } parts[] = {
        { "master",    at_master_main    },
        { "agent",     at_agent_main     },
        { "scheduler", at_scheduler_main },
        { "dev",       at_dev_main       },
    };

    for (size_t i = 0; argc > 1 && i < sizeof parts / sizeof *parts; i++) {
        if (strcmp(argv[1], parts[i].name) == 0) {
            at_log_as(parts[i].name);
            return parts[i].run(argc - 1, argv + 1);
        }
    }
    return -1;
}

/**
 * Runs a command.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int main(int argc, char **argv) {
    int part = run_part(argc, argv);
    if (part >= 0) {
        return part;
    }

    int i = parse_options(argc, argv);
    if (strcmp(argv[i], "cert") == 0) {
        return at_cert_command(argc - i - 1, argv + i + 1);
    }
    parse_command(argc - i - 1, argv + i);
    run();

    at_view_clear(&view);
    free((char *)(uintptr_t)document.data);
    free(spec.ports);
    at_mounts_free(spec.mounts, spec.nmounts);
    free(spec.env);
    return status;
}
