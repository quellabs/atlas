/* atlas: look at the cluster, and run and stop tasks by hand. The parts that
 * keep running start here too. */
#include "atlas/session.h"
#include "atlas/state.h"
#include "atlas/tls.h"
#include "cli/init.h"
#include "cli/ask.h"
#include "cli/recover.h"
#include "cli/config.h"
#include "cli/create.h"
#include "cli/files.h"
#include "cli/password.h"
#include "cli/programs.h"
#include "cli/progress.h"
#include "cli/settings.h"
#include "cli/upgrade.h"
#include "core/json.h"
#include "core/util.h"
#include "core/view.h"
#include "net/block.h"
#include "net/instance.h"
#include "services/edit.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define CONNECT_MS     10000
#define UPGRADE_MS     120000 /* for a master to return, if there is only one */
#define MAX_BACKOFF_MS 1000

static at_net    *net;
static at_client *client;
static at_view    view;
static at_block   block; /* what to block, or not any more */

static enum {
    NODES,
    TASKS,
    RUN,
    STOP,
    MASTERS,
    REMOVE_MASTER,
    REMOVE_NODE,
    TRUST_NODE,
    MANAGERS,
    REMOVE_MANAGER,
    BLOCK,
    BLOCKED,
    DEPLOY,
    SERVICES,
    STATUS,
    LOGS,
    CONNECT,
    UPGRADE,
    PASSWORD
} command;

static int status = 1;
static int synced;

/* which cluster */
static const char       *masters[AT_MAX_MASTERS];
static size_t            nmasters;
static const char       *tls_dir;
static at_settings       settings;
static at_known_cluster *known;                       /* the settings tell which; or NULL */
static char             *instance_file, *leave_how;   /* of that cluster */
static const char       *connect_addr, *connect_name; /* atlas connect */
static int               connect_leave;

/* run */
static at_task     spec;
static const char *on_node;
static uint64_t    seq;
static int         until_end; /* wait until it has ended */
static int         accepted;
/* stop */
static char        stop_owner[AT_ID_MAX + 1];
static const char *stop_id;
/* tasks */
static int show_all;
/* deploy, services, status */
static at_document document;
static at_services services;
static int         no_wait, replace;
static size_t      logins_done; /* how many of those in the settings the cluster has */
static int         deployed;
static int         supervisor_known, supervisor_there; /* whether we know that, and whether it is connected */
static at_progress progress;
static uv_timer_t  progress_timer;
/* logs */
static const char          *logs_name;
static uint32_t             log_lines = 100;
static const at_view_task **log_tasks;
static size_t               nlog_tasks, log_next;

/**
 * Ends the program.
 * @param code  the exit status
 */
static void finish(int code) {
    status = code;
    at_net_stop(net);
}

/* ---- what the master told us ---- */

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
 * Ends the program if that is what it was waiting for: the task to run, or to
 * stop, has got there.
 * @param t  the task
 */
static void check_task(const at_task_info *t) {
    const at_task_status *s     = &t->status;
    int                   ended = at_task_final(s->state);
    if (command == STOP && !ended) {
        return;
    }
    print_state(t);

    /* End with what the command waited for: a stop that is done, a task that
     * has ended, or one that runs when we need not wait for its end. */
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
 * Prints which ports of a node are taken, as a column.
 * @param n  the node
 */
static void print_ports(const at_node_info *n) {
    int width = 0;
    for (uint32_t i = 0; i < n->nports; i++) {
        char name[AT_PORT_NAME];
        at_view_port_name(&n->ports[i], name);
        width += printf("%s%s", i ? "," : "", name);
    }
    printf("%*s", width < 18 ? 18 - width : 0, "");
}

/**
 * Prints the nodes.
 */
static void print_nodes(void) {
    printf("%-20s %-6s %-14s %15s %21s  %-18s %s\n", "NODE", "STATUS", "PLATFORM", "CPU USED", "MEMORY USED (MiB)", "PORTS USED", "VOLUMES");

    for (size_t i = 0; i < view.nnodes; i++) {
        const at_node_info *n = &view.nodes[i]->info;
        char                platform[2 * AT_ID_MAX + 2], cpu[32], memory[48];
        if (n->status == AT_NODE_REMOVED) {
            continue;
        }

        /* CPU in cores and memory in MiB, each as used / total. */
        snprintf(platform, sizeof platform, "%s/%s", n->os, n->arch);
        snprintf(cpu, sizeof cpu, "%.2f / %.2f", n->used.cpu_milli / 1000.0, n->total.cpu_milli / 1000.0);
        snprintf(memory, sizeof memory, "%llu / %llu", (unsigned long long)(n->used.memory >> 20),
                 (unsigned long long)(n->total.memory >> 20));

        printf("%-20s %-6s %-14s %15s %21s  ", n->id, at_node_status_word(n->status), platform, cpu, memory);
        print_ports(n);
        for (uint32_t k = 0; k < n->nvolumes; k++) {
            printf(" %s", n->volumes[k]);
        }
        printf("\n");
    }
}

/**
 * Names the health of a task.
 * @param health  an at_health
 * @return        the name, or "" if it has no health check
 */
static const char *health_name(int health) {
    static const char *const names[] = { "", "health not known yet", "healthy", "unhealthy" };
    return health <= AT_HEALTH_BAD ? names[health] : "";
}

/**
 * Prints the tasks; those that have ended only if asked.
 */
static void print_tasks(void) {
    printf("%-36s %-16s %-10s %-20s %s\n", "TASK", "NODE", "STATE", "IMAGE", "DETAIL");

    size_t hidden = 0;
    for (size_t i = 0; i < view.ntasks; i++) {
        const at_task_info *t = &view.tasks[i]->info;
        if (!show_all && at_task_final(t->status.state)) {
            hidden++;
            continue;
        }

        /* What to say besides the state: a warning, or what fits the state. */
        char detail[AT_TEXT_MAX + 32] = "";
        if (t->doubtful) {
            snprintf(detail, sizeof detail, "warning: the master that signed it was blocked after the recovery; look at it");
        } else if (t->status.state == AT_TASK_EXITED) {
            snprintf(detail, sizeof detail, "code %d%s%s", t->status.exit_code, *t->status.message ? ", " : "", t->status.message);
        } else if (t->status.state == AT_TASK_RUNNING) {
            snprintf(detail, sizeof detail, "%s", health_name(t->status.health));
        } else {
            snprintf(detail, sizeof detail, "%s", t->status.message);
        }

        char name[2 * AT_ID_MAX + 2];
        snprintf(name, sizeof name, "%s/%s", t->status.task.owner, t->status.task.id);
        const char *state = t->stopping && !at_task_final(t->status.state) ? "stopping" : at_task_state_name(t->status.state);
        printf("%-36s %-16s %-10s %-20s %s\n", name, t->node, state, t->image, detail);
    }

    if (hidden) {
        fflush(stdout);
        fprintf(stderr, "%zu that have ended are not shown; see atlas tasks --all\n", hidden);
    }
}

/**
 * Chooses where to run a task: the connected node with the most free memory
 * that has room for it. This is the supervisor.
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
        fprintf(stderr, "no connected node has room for this task, and the volumes and free ports it needs\n");
        finish(1);
        return;
    }

    if (node != chosen) {
        snprintf(chosen, sizeof chosen, "%s", node);
        on_node = chosen; /* the view it came from may go */
    }

    /* The sequence number is chosen once, so that every send is the same
     * claim. */
    at_placement p = { chosen, spec };
    seq            = seq ? seq : at_random64() | 1;
    at_claim claim = { seq, &p, NULL, 1, 0 };

    at_buf b = { 0 };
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
 * Reads how something went. Exits if the message is not valid.
 * @param f      the message
 * @param arena  owns what is read
 * @return       how it went
 */
static at_master_result read_result(const at_frame *f, at_arena *arena) {
    at_master_result r;
    if (at_decode_master_result(arena, f->data, f->len, &r) != AT_OK) {
        at_die("bad message from the master");
    }
    return r;
}

/**
 * Handles the answer to that.
 * @param f  the message
 */
static void got_master_result(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);
    if (!r.ok) {
        fprintf(stderr, "refused: %s\n", r.message);
    } else {
        printf("%s removed\n", document.name);
    }
    at_arena_free(&arena);
    finish(!r.ok);
}

/* ---- deploying, and looking at services ---- */

/**
 * Sends a message about the services' description. It goes along only when it
 * is to be stored.
 * @param type  the message type
 */
static void send_document(uint16_t type) {
    int         whole = type == AT_MSG_DOCUMENT_SET || type == AT_MSG_SECRET_SET;
    at_document m     = { document.name, NULL, 0 };
    at_buf      b     = { 0 };
    if (at_encode_document(&b, whole ? &document : &m) != AT_OK) {
        at_misuse("atlas --help", "\"%s\" is not a valid ID", m.name);
    }
    at_client_send(client, type, 1, &b);
    at_buf_free(&b);
}

/**
 * Asks for the state of the cluster, and whether the supervisor is connected.
 */
static void watch_services(void) {
    at_buf empty     = { 0 };
    supervisor_known = 0;
    send_document(AT_MSG_MANAGER);
    at_client_send(client, AT_MSG_WATCH, 0, &empty);
}

/**
 * Handles the answer to whether the supervisor is connected.
 * @param f  the message
 */
static void got_supervisor(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r;
    if (at_decode_master_result(&arena, f->data, f->len, &r) == AT_OK) {
        supervisor_known = 1;
        supervisor_there = r.ok;
    }
    at_arena_free(&arena);
}

/**
 * Looks how the deploy is going, until all is well or something is stuck.
 * @param timer  the timer
 */
static void on_progress(uv_timer_t *timer) {
    static unsigned ticks;
    if (++ticks % 4 == 0) {
        send_document(AT_MSG_MANAGER);
    }
    if (!synced || !supervisor_known) {
        return;
    }

    int r = at_progress_step(&progress, &view, document.name, &services, supervisor_there, uv_now(timer->loop));
    if (r == AT_PROGRESS_DONE) {
        printf("all is well\n");
        finish(0);
    } else if (r == AT_PROGRESS_STUCK) {
        fprintf(stderr, "Deployed, but not all is well. The supervisor keeps trying; see atlas status and atlas logs.\n");
        finish(1);
    }
}

/**
 * Reads the description of the services that a message has.
 * @param f      the message
 * @param arena  owns what is decoded
 * @param m      set to it
 * @return       nonzero if there is one, and it is not empty
 */
static int read_document(const at_frame *f, at_arena *arena, at_document *m) {
    return at_decode_document(arena, f->data, f->len, m) == AT_OK && m->len;
}

/**
 * Deploys, now that we know what was deployed before: not if someone has
 * changed that on the web page.
 * @param f  the message with it
 */
static void deploy_over(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    int         some = read_document(f, &arena, &m);

    /* It would undo changes made on the web page: say which, and deploy
     * nothing. */
    if (some && at_edit_undone(stderr, (const char *)m.data, m.len, (const char *)document.data, document.len)) {
        fprintf(stderr, "Nothing has been deployed. To get the services as they are now: atlas services > FILE\n");
        fprintf(stderr, "To deploy this file all the same: atlas deploy --replace FILE\n");
        finish(1);
    } else {
        send_document(AT_MSG_DOCUMENT_SET);
    }
    at_arena_free(&arena);
}

/**
 * Starts a deploy: first the cluster gets the logins for registries that are
 * in the settings, one by one.
 */
static void start_deploy(void) {
    if (logins_done == settings.nlogins) {
        send_document(replace ? AT_MSG_DOCUMENT_SET : AT_MSG_DOCUMENT_GET);
        return;
    }

    at_buf b = { 0 };
    if (at_encode_login(&b, &settings.logins[logins_done]) == AT_OK) {
        at_client_send(client, AT_MSG_LOGIN_SET, 1, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the answer to a login, and goes on with the deploy if it was stored.
 * @param f  the message
 */
static void got_login(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);

    if (!r.ok) {
        fprintf(stderr, "cannot log in to %s: %s\n", settings.logins[logins_done].registry, r.message);
        fprintf(stderr, "Nothing has been deployed. The logins are in .atlas/config.json, in your home directory.\n");
        finish(1);
    } else {
        if (*r.message) {
            printf("%s\n", r.message);
            fflush(stdout);
        }

        /* On to the next login, or to the deploy itself. */
        logins_done++;
        start_deploy();
    }
    at_arena_free(&arena);
}

/**
 * Sends the password: the secret of the supervisor whose page it is for.
 */
static void send_password(void) {
    send_document(AT_MSG_SECRET_SET);
}

/**
 * Handles whether the password has been stored.
 * @param f  the message
 */
static void got_password(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);
    if (r.ok) {
        printf("The password is set. The web page is on the server of the supervisor, at port 7480:\n");
        printf(tls_dir ? "  https://SERVER:7480\n" : "  http://127.0.0.1:7480\n");
    } else {
        fprintf(stderr, "The password has not been set: %s\n", r.message);
    }
    finish(!r.ok);
    at_arena_free(&arena);
}

/**
 * Handles the news that the services have been stored.
 */
static void on_deployed(void) {
    deployed = 1;
    printf("deployed %zu services\n", services.n);
    fflush(stdout);
    if (no_wait) {
        finish(0);
        return;
    }
    watch_services();
    uv_timer_start(&progress_timer, on_progress, 0, 500);
}

/**
 * Remembers which tasks had ended before this deploy: they do not count
 * against it.
 */
static void note_ended(void) {
    for (size_t i = 0; i < view.ntasks; i++) {
        view.tasks[i]->ended_before = at_task_final(view.tasks[i]->info.status.state);
    }
}

/**
 * Remembers which services were deployed.
 * @param f  the message with their description
 */
static void got_services(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    char        error[256];

    if (!read_document(f, &arena, &m)) {
        fprintf(stderr, "nothing has been deployed; see atlas deploy\n");
        finish(1);
    } else if (!at_services_parse(&services, (const char *)m.data, m.len, error, sizeof error)) {
        fprintf(stderr, "what was deployed is not valid: %s\n", error);
        finish(1);
    }
    at_arena_free(&arena);
}

/**
 * Prints the description of the services, exactly as it was deployed.
 * @param f  the message with it
 */
static void print_document(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    int         some = read_document(f, &arena, &m);

    /* Byte for byte: Windows would otherwise turn each newline into two
     * characters. */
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

/* ---- the output of tasks ---- */

static uv_timer_t connect_timer;
static void       on_connect_timeout(uv_timer_t *t);

/**
 * Gives up on getting a task's output.
 * @param t  the timer
 */
static void on_log_timeout(uv_timer_t *t) {
    (void)t;
    fprintf(stderr, "no answer from its node\n");
    finish(1);
}

/**
 * Asks for the output of the next task.
 */
static void ask_log(void) {
    if (log_next == nlog_tasks) {
        finish(status < 0);
        return;
    }
    const at_task_info *t = &log_tasks[log_next++]->info;
    if (nlog_tasks > 1) {
        printf("%s==> %s/%s on %s <==\n", log_next > 1 ? "\n" : "", t->status.task.owner, t->status.task.id, t->node);
    }

    at_log_request m = { t->status.task, log_lines };
    at_buf         b = { 0 };
    if (at_encode_log_request(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_LOGS, 1, &b);
    }
    at_buf_free(&b);
    uv_timer_start(&connect_timer, on_log_timeout, CONNECT_MS, 0);
}

/**
 * Handles the output of a task.
 * @param f  the message
 */
static void got_log(const at_frame *f) {
    at_arena     arena = { 0 };
    at_log_lines m;
    if (at_decode_log_lines(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    uv_timer_stop(&connect_timer);
    if (m.ok) {
        fwrite(m.data, 1, m.len, stdout);
    } else {
        fprintf(stderr, "no output: %.*s\n", (int)m.len, (const char *)m.data);
        status = -1; /* but go on with the others */
    }
    fflush(stdout);
    at_arena_free(&arena);
    ask_log();
}

/**
 * Checks whether a task is meant by the name that was given: its own, or that
 * of its service.
 * @param t  the task
 * @return   nonzero if it is
 */
static int log_wanted(const at_task_info *t) {
    char full[2 * AT_ID_MAX + 2];
    snprintf(full, sizeof full, "%s/%s", t->status.task.owner, t->status.task.id);
    return strcmp(full, logs_name) == 0 || strcmp(t->status.task.id, logs_name) == 0 || strcmp(t->group, logs_name) == 0;
}

/**
 * Finds the tasks whose output is wanted, and starts asking for it: all that
 * have not ended, or else the one that ended last.
 */
static void start_logs(void) {
    const at_view_task *ended = NULL;
    log_tasks                 = at_xcalloc(view.ntasks + 1, sizeof *log_tasks);

    for (size_t i = 0; i < view.ntasks; i++) {
        const at_view_task *t = view.tasks[i];
        if (!log_wanted(&t->info)) {
            continue;
        }
        if (at_task_final(t->info.status.state)) {
            ended = t;
        } else {
            log_tasks[nlog_tasks++] = t;
        }
    }

    if (!nlog_tasks && ended) {
        log_tasks[nlog_tasks++] = ended;
    }
    if (nlog_tasks) {
        ask_log();
    } else {
        fprintf(stderr, "there is no task or service %s that runs or has run lately\n", logs_name);
        finish(1);
    }
}

/* ---- upgrading ---- */

/**
 * Asks how the upgrade is going.
 * @param timer  the timer
 */
static void on_upgrade_timer(uv_timer_t *timer) {
    (void)timer;
    at_upgrade_tick(client);
}

/**
 * Goes on with the upgrade, or finishes.
 * @param result  the exit status, or AT_UPGRADE_GOES_ON
 */
static void upgrade(int result) {
    if (result != AT_UPGRADE_GOES_ON) {
        finish(result);
    } else if (!uv_is_active((uv_handle_t *)&progress_timer)) {
        uv_timer_start(&progress_timer, on_upgrade_timer, 1000, 1000);
    }
}

/* ---- managers ---- */

/**
 * Asks for the managers, or to remove one.
 */
static void ask_managers(void) {
    at_buf empty = { 0 };
    if (command == MANAGERS) {
        at_client_send(client, AT_MSG_MANAGERS, 1, &empty);
    } else {
        send_document(AT_MSG_MANAGER_REMOVE);
    }
}

/**
 * Prints the managers.
 * @param f  the message with the list
 */
static void print_managers(const at_frame *f) {
    at_arena        arena = { 0 };
    at_manager_list list;
    if (at_decode_manager_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }

    printf("%-20s %-10s %7s %9s %13s\n", "MANAGER", "STATUS", "TASKS", "CPU", "MEMORY (MiB)");
    for (uint32_t i = 0; i < list.nmanagers; i++) {
        const at_manager_info *m = &list.managers[i];
        printf("%-20s %-10s %7u %9.2f %13llu\n", m->id, m->connected ? "connected" : "away", m->ntasks, m->used.cpu_milli / 1000.0, (unsigned long long)(m->used.memory >> 20));
    }
    at_arena_free(&arena);
    finish(0);
}

/**
 * Handles the answer to whether a manager could be removed.
 * @param f  the message
 */
static void got_removed(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);
    if (r.ok) {
        printf("%s removed%s%s\n", document.name, *r.message ? "; " : "", r.message);
    } else {
        fprintf(stderr, "cannot remove %s: %s\n", document.name, r.message);
    }
    finish(!r.ok);
    at_arena_free(&arena);
}

/* ---- trusting an unverified node ---- */

static int trusting; /* the person said yes */
static int yes;      /* --yes: do not ask */

/**
 * Prints what trusting a node takes over, and asks whether to do that; or
 * takes --yes for that. See docs/recovery.md.
 * @param f  the message, an at_trust_list
 */
static void got_containers(const at_frame *f) {
    at_arena      arena = { 0 };
    at_trust_list m;
    if (at_decode_trust_list(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("the master's answer is not valid");
    }

    if (*m.why) {
        fprintf(stderr, "cannot trust %s: %s\n", document.name, m.why);
        finish(1);
        at_arena_free(&arena);
        return;
    }

    printf("Node %s has these containers, which nothing shows to come from this cluster:\n", document.name);
    for (uint32_t i = 0; i < m.ntasks; i++) {
        const at_task_start *t = &m.tasks[i];
        printf("  %s/%-30s %s\n", t->owner, t->task.id, t->task.image);
    }

    if (m.others) {
        printf("And %u that do not say which task they are: they stay as they are.\n", (unsigned)m.others);
    }
    printf("\nTrusting it makes these tasks of this cluster, because you say so. First make sure that\n"
           "nothing else runs them: the cluster that it came from is not active any more.\n");
    at_arena_free(&arena);

    if (yes) {
        trusting = 1;
        send_document(AT_MSG_NODE_TRUST);
        return;
    }
    printf("Trust %s? ", document.name);
    at_ask();
}

/**
 * Handles the person's answer.
 * @param line  the line, or NULL at the end of the input
 */
static void on_answer(const char *line) {
    if (line && strncmp(line, "yes", 3) == 0) {
        trusting = 1;
        send_document(AT_MSG_NODE_TRUST);
    } else {
        printf("%sNothing was done.\n", line ? "" : "\n");
        finish(1);
    }
}

/**
 * Handles the master's answer to trusting a node.
 * @param f  the message
 */
static void got_trusted(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);
    if (r.ok) {
        printf("%s is trusted: its containers are taken over, and then it is up\n", document.name);
    } else {
        fprintf(stderr, "cannot trust %s: %s\n", document.name, r.message);
    }
    finish(!r.ok);
    at_arena_free(&arena);
}

/* ---- blocked certificates ---- */

/**
 * Signs what is to be blocked with our own key, as the masters check who did
 * it, and workers keep it. Whoever blocks their own ID does not shut out the
 * certificate that they use: only those made before it.
 * @param cert       our certificate
 * @param signature  room for the signature
 */
static void sign_block(const at_cert *cert, uint8_t signature[AT_MAX_SIGNATURE]) {
    at_signer who;
    uint64_t  now = (uint64_t)time(NULL);
    block.cluster = at_net_cluster(net);
    block.at      = now;
    block.until   = block.blocked ? now : 0;

    /* If that would shut out the certificate that signed it, block only
     * those made before it, and sign again. */
    for (int again = 0; again < 2; again++) {
        if (!at_block_sign(&block, cert, tls_dir, signature) || !at_block_check(at_net_tls(net), block.cluster, &block, cert, &who)) {
            at_die("cannot sign with your key in %s", tls_dir);
        }
        if (!block.blocked || strcmp(block.id, who.id) != 0 || block.until < who.made) {
            return;
        }
        block.until = who.made - 1;
    }
}

/**
 * Asks to block certificates, or which ones are.
 */
static void ask_blocks(void) {
    static uint8_t signature[AT_MAX_SIGNATURE];
    at_buf         b = { 0 }, own = { 0 };
    at_cert        cert = { 0 };
    if (command == BLOCKED) {
        at_client_send(client, AT_MSG_BLOCKS, 1, &b);
        return;
    }
    if (!at_net_tls(net) || !at_cert_read(tls_dir, &own)) {
        at_die("blocking takes your certificate and key, and %s has none", tls_dir ? tls_dir : "this command");
    }

    cert             = (at_cert){ own.data, (uint32_t)own.len };
    at_block_set one = { &block, 1, &cert, 1 };
    sign_block(&cert, signature);
    if (at_encode_block_set(&b, &one) == AT_OK) {
        at_client_send(client, AT_MSG_BLOCK, 1, &b);
    } else {
        at_misuse("atlas --help", "\"%s\" is not an ID", block.id);
    }
    at_buf_free(&b);
    at_buf_free(&own);
}

/**
 * Waits until the time up to which certificates are blocked is over, so that
 * one that is made next is a new one. That takes a second at most.
 */
static void outwait_block(void) {
    for (int i = 0; i < 30 && (uint64_t)time(NULL) <= block.until; i++) {
        uv_sleep(50);
    }
}

/**
 * Handles the answer to whether certificates could be blocked.
 * @param f  the message
 */
static void got_blocked(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = read_result(f, &arena);

    if (r.ok) {
        if (block.blocked) {
            outwait_block();
        }
        printf("%s\n", r.message);
    } else {
        fprintf(stderr, "cannot %s %s: %s\n", block.blocked ? "block" : "unblock", block.id, r.message);
    }
    finish(!r.ok);
    at_arena_free(&arena);
}

/**
 * Writes a time.
 * @param out      set to the text
 * @param size     room in out
 * @param seconds  the time, in seconds since 1970
 */
static void show_time(char *out, size_t size, uint64_t seconds) {
    time_t           when = (time_t)seconds;
    const struct tm *tm   = gmtime(&when);
    if (!tm || !strftime(out, size, "%Y-%m-%d %H:%M:%S", tm)) {
        snprintf(out, size, "?");
    }
}

/**
 * Prints what was done about a certificate.
 * @param m  the block
 */
static void print_block(const at_block_info *m) {
    char until[32] = "", at[32], made[32];
    if (m->blocked) {
        show_time(until, sizeof until, m->until);
    }
    show_time(at, sizeof at, m->at);
    show_time(made, sizeof made, m->by_made);
    printf("%-20s %-10s %-20s %-20s %-20s %s\n", m->id, m->blocked ? "blocked" : "unblocked", until, at, m->by, made);
}

/**
 * Prints the blocked certificates; what was done before only if asked.
 * @param f  the message with the list
 */
static void print_blocks(const at_frame *f) {
    at_arena      arena = { 0 };
    at_block_list list;
    if (at_decode_block_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }

    printf("Times are in UTC.\n");
    printf("%-20s %-10s %-20s %-20s %-20s %s\n", "ID", "", "IF MADE UNTIL", "DONE AT", "BY", "WITH A CERTIFICATE MADE AT");

    /* Only the last thing done about an ID counts, unless all is asked. */
    for (uint32_t i = 0; i < list.nblocks; i++) {
        int last = 1;
        for (uint32_t k = i + 1; k < list.nblocks; k++) {
            last = last && strcmp(list.blocks[k].id, list.blocks[i].id) != 0;
        }
        if (show_all || (last && list.blocks[i].blocked)) {
            print_block(&list.blocks[i]);
        }
    }
    at_arena_free(&arena);
    finish(0);
}

/* ---- session ---- */

/**
 * Called once connected: asks for what the command needs.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf empty = { 0 };
    uv_timer_stop(&connect_timer);

    switch (command) {
    case UPGRADE:
        upgrade(at_upgrade_connected(c));
        break;
    case REMOVE_MASTER:
        send_document(AT_MSG_MASTER_REMOVE);
        break;

    case BLOCK:
    case BLOCKED:
        ask_blocks();
        break;
    case MANAGERS:
    case REMOVE_MANAGER:
        ask_managers();
        break;

    case REMOVE_NODE:
        send_document(AT_MSG_NODE_REMOVE);
        break;
    case TRUST_NODE:
        send_document(trusting ? AT_MSG_NODE_TRUST : AT_MSG_NODE_CONTAINERS);
        break;

    case PASSWORD:
        send_password();
        break;
    case SERVICES:
        send_document(AT_MSG_DOCUMENT_GET);
        break;

    /* Once deployed, a new connection only watches how it goes. */
    case DEPLOY:
        if (deployed) {
            watch_services();
        } else {
            start_deploy();
        }
        break;

    /* The rest look at the state of the cluster, or at the masters. */
    case STATUS:
        send_document(AT_MSG_DOCUMENT_GET);
        watch_services();
        break;
    default:
        at_client_send(c, command == MASTERS ? AT_MSG_MASTERS : AT_MSG_WATCH, 0, &empty);
        break;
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
    if (command == DEPLOY && !progress.started) {
        note_ended();
    } else if (command == STATUS) {
        finish(!at_progress_print(&view, document.name, &services, supervisor_there));
    } else if (command == LOGS) {
        start_logs();
    }

    if (command == NODES) {
        print_nodes();
        finish(0);
    } else if (command == TASKS) {
        print_tasks();
        finish(0);
    }

    if (command == RUN) {
        run_task();
    } else if (command == STOP) {
        send_stop();
    }
}

/**
 * Handles a message from the master.
 * @param c    the session with the master
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    switch (f->type) {
    case AT_MSG_UPGRADE_RESULT:
    case AT_MSG_PIECE_GET:
    case AT_MSG_SERVERS:
        upgrade(at_upgrade_message(c, f));
        break;

    /* The state of the cluster. */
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
        on_deployed();
        break;
    case AT_MSG_SECRET_SET:
        got_password(f);
        break;

    case AT_MSG_DOCUMENT_GET:
        if (command == STATUS) {
            got_services(f);
        } else if (command == DEPLOY) {
            deploy_over(f);
        } else {
            print_document(f);
        }
        break;

    case AT_MSG_BLOCK:
        got_blocked(f);
        break;
    case AT_MSG_BLOCKS:
        print_blocks(f);
        break;

    case AT_MSG_MANAGER:
        got_supervisor(f);
        break;
    case AT_MSG_MANAGERS:
        print_managers(f);
        break;

    case AT_MSG_MANAGER_REMOVE:
    case AT_MSG_NODE_REMOVE:
        got_removed(f);
        break;

    case AT_MSG_NODE_CONTAINERS:
        got_containers(f);
        break;
    case AT_MSG_NODE_TRUST:
        got_trusted(f);
        break;

    case AT_MSG_LOGIN_SET:
        got_login(f);
        break;
    case AT_MSG_LOG:
        got_log(f);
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

    if (command == UPGRADE) { /* the leader has its turn too; or else another leads now */
        uv_timer_start(&connect_timer, on_connect_timeout, UPGRADE_MS, 0);
        return;
    }
    if ((until_end && seq) || deployed) { /* it may take long; whichever master comes next knows how it is going */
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
 * @param t  the timer
 */
static void on_connect_timeout(uv_timer_t *t) {
    (void)t;
    fprintf(stderr, "cannot reach a master that leads, at");
    for (size_t i = 0; i < nmasters; i++) {
        fprintf(stderr, "%s %s", i ? "," : "", masters[i]);
    }
    fprintf(stderr, "\nTo use another cluster: atlas connect NAME\n");
    finish(1);
}

/* ---- arguments ---- */

#define HELP "atlas --help"

/**
 * Explains the commands.
 * @param out  where to
 */
static void print_usage(FILE *out) {
    fprintf(out, "usage: atlas [--master ADDR]... [--tls DIR] COMMAND\n");

    fprintf(out, "\n"
                 "Clusters, on your own computer:\n"
                 "  init NAME YOU              make the CA of the cluster NAME, and your identity in it;\n"
                 "                             again with another YOU, an identity for another admin\n"
                 "  connect ADDR NAME [--tls DIR]\n"
                 "                             the masters of NAME are at ADDR: make it the current\n"
                 "                             cluster, which all commands work on. DIR has your\n"
                 "                             certificate, if atlas init made it elsewhere\n");

    fprintf(out, "  connect NAME               make another cluster that you know the current one\n"
                 "  connect NAME --leave       forget which instance of NAME it is, after a new start\n"
                 "  connect                    which clusters you know, and which is current\n");

    fprintf(out, "\n"
                 "Services, which keep running:\n"
                 "  deploy [--no-wait] [--replace] FILE [ID]\n"
                 "                             run these services and no others, and wait until they\n"
                 "                             do; ID is their supervisor's, default services; with\n"
                 "                             --replace even if they were changed on the web page\n");

    fprintf(out, "  password [ID]              set the password of the web page; ID as for services\n"
                 "  status [ID]                how the services are doing\n"
                 "  logs [--lines N] NAME      what a service or task has written; default 100 lines\n"
                 "  services [ID]              print what was deployed\n");

    fprintf(out, "\n"
                 "Tasks, which run once:\n"
                 "  run [options] IMAGE [ARG]...\n"
                 "      --name ID              default: random\n"
                 "      --node NODE            default: the one with the most free memory\n");

    fprintf(out, "      --cpu N                default 0.1\n"
                 "      --memory SIZE          default 64m\n"
                 "      --port HOST:CONTAINER[/udp][/local]\n"
                 "                             local: only that machine can reach it\n"
                 "      --mount VOLUME:PATH[:ro]\n"
                 "      --stop-timeout SECS    default 10\n"
                 "      --env NAME=VALUE\n"
                 "      --wait                 until it has ended, and exit with its code\n");

    fprintf(out, "  stop TASK                  as shown by atlas tasks\n"
                 "  tasks [--all]              list the tasks; with --all also those that ended\n");

    fprintf(out, "\n"
                 "The cluster:\n"
                 "  nodes                      list the nodes\n"
                 "  nodes remove ID            forget a machine that is gone; its tasks are lost\n"
                 "  nodes trust ID [--yes]     take over the containers of an unverified node, after\n"
                 "                             a recovery: see docs/recovery.md\n");

    fprintf(out, "  masters                    list the masters\n"
                 "  masters remove ID          take a master out; a new one joins by itself\n"
                 "  managers                   list the managers, and what they use\n"
                 "  managers remove ID         stop the tasks of a manager that is gone, and forget it\n"
                 "  cert block ID              one was lost or stolen: none that was made for ID until\n"
                 "                             now works any more; a new one does\n"
                 "  cert unblock ID\n"
                 "  cert blocked [--all]       which are; with --all everything that was done\n");

    fprintf(out, "  upgrade FILE               replace Atlas on all servers by the program FILE, one\n"
                 "                             server at a time, signed with the cluster's CA\n"
                 "  upgrade                    which Atlas every server has\n"
                 "  recover ADDR [--yes]       the masters are lost: make the one at ADDR lead the\n"
                 "                             cluster again, with the CA's key; see docs/recovery.md\n"
                 "  recover [ADDR] --done      the recovery is done: accept claims again\n"
                 "  version                    which Atlas this is\n");

    fprintf(out, "\n"
                 "These keep running, on servers:\n"
                 "  master FOLDER              keeps the state of the cluster\n"
                 "  worker FOLDER              runs containers\n"
                 "  manager supervisor FOLDER  keeps the services running\n"
                 "  manager names FOLDER       lets services find each other by name\n"
                 "  manager NAME -- PROGRAM    a manager of your own, see atlas manager --help\n");

    fprintf(out, "The FOLDER has its settings. These make one of the current cluster, to copy to the\n"
                 "server:\n"
                 "  master --create-config NAME [--new-cluster] [--address ADDR]\n"
                 "  worker --create-config NAME\n"
                 "  manager supervisor --create-config services\n"
                 "  manager names --create-config names-1 ADDRESS --forward ADDRESS\n");

    fprintf(out, "For their options: atlas worker --help, and so on. All three, to try Atlas on this\n"
                 "machine, without a FOLDER: atlas dev [WORKER OPTION]...\n"
                 "\n"
                 "For scripts: --master and --tls, or ATLAS_MASTER (separated by commas) and ATLAS_TLS,\n"
                 "go before the current cluster.\n");
}

/**
 * Adds a port to the task to run.
 * @param s  the port, as HOST:CONTAINER[/udp]
 */
static void add_port(const char *s) {
    at_port p;
    if (!at_parse_port(s, &p)) {
        at_misuse(HELP, "\"%s\" is not a port: write HOST:CONTAINER, such as 8080:80", s);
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
        at_misuse(HELP, "\"%s\" is not a mount: write VOLUME:PATH, such as data:/app/data", s);
    }
    spec.nmounts++;
}

static const char *const run_options[] = { "--name", "--node", "--cpu", "--memory", "--port", "--mount", "--stop-timeout", "--env", NULL };

/**
 * Handles an option of the run command that has a value.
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

    if (strcmp(a, "--cpu") == 0 && at_parse_cpu(v)) {
        spec.resources.cpu_milli = at_parse_cpu(v);
        return;
    }
    if (strcmp(a, "--memory") == 0 && at_parse_memory(v) >= AT_MIN_MEMORY) {
        spec.resources.memory = at_parse_memory(v);
        return;
    }

    if (strcmp(a, "--port") == 0) {
        add_port(v);
        return;
    }
    if (strcmp(a, "--mount") == 0) {
        add_mount(v);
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
    at_bad_option(HELP, run_options, a, v);
}

/**
 * Reads the options of the run command.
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
            at_bad_option(HELP, run_options, argv[i], NULL);
        }
    }

    /* Then the image; what follows it are its arguments. */
    if (i >= argc) {
        at_misuse(HELP, "atlas run needs an image, such as nginx:1.29");
    }
    spec.image = argv[i++];
    spec.args  = (const char **)(argv + i);
    spec.nargs = (uint32_t)(argc - i);
}

/* ---- main ---- */

/**
 * Adds addresses of masters.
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
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the index of the command
 */
static int parse_options(int argc, char **argv) {
    static const char *const options[] = { "--master", "--tls", NULL };
    int                      i         = 1;
    for (; i < argc && argv[i][0] == '-'; i += 2) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            exit(0);
        }

        if (i + 1 == argc) {
            at_bad_option(HELP, options, argv[i], NULL);
        } else if (strcmp(argv[i], "--master") == 0) {
            add_masters(argv[i + 1]);
        } else if (strcmp(argv[i], "--tls") == 0) {
            tls_dir = argv[i + 1];
        } else {
            at_bad_option(HELP, options, argv[i], argv[i + 1]);
        }
    }

    if (i >= argc) {
        print_usage(stderr);
        exit(2);
    }
    return i;
}

/**
 * Finds out which cluster to use: the current one, unless other masters were
 * named. What was remembered describes one cluster as a whole, so it does not
 * count then.
 */
static void choose_cluster(void) {
    const char *env = getenv("ATLAS_MASTER");
    if (!tls_dir) {
        tls_dir = getenv("ATLAS_TLS");
    }
    if (!nmasters && env) {
        add_masters(env);
    }

    if (!nmasters && at_settings_read(&settings) && (known = at_settings_current(&settings)) != NULL) {
        if (!known->nmasters) {
            at_misuse(HELP, "where are the masters of %s? First: atlas connect ADDRESS %s", known->name, known->name);
        }
        nmasters = known->nmasters;
        memcpy(masters, known->masters, sizeof masters);
        if (!tls_dir) {
            tls_dir = at_settings_identity(known->name); /* stays for good */
        }

        /* Only a master of our instance is believed about where the others
         * are, as workers do it. */
        instance_file = at_settings_instance_file(known->name);
        leave_how     = at_xcalloc(1, 2 * AT_ID_MAX);
        snprintf(leave_how, 2 * AT_ID_MAX, "atlas connect %s --leave", known->name);
    }
    if (!nmasters) {
        add_masters("127.0.0.1:7400");
    }
}

/**
 * Remembers where to find the masters of a cluster, with the certificates to
 * use, and makes it the current cluster. Nothing is sent: the commands that
 * need the cluster connect to it, and check it then.
 * @return  the exit status
 */
static int connect_to(void) {
    at_settings_read(&settings);
    if (tls_dir && *tls_dir) {
        char cluster[AT_ID_MAX + 1];
        if (!at_cert_ca_cluster(tls_dir, cluster, sizeof cluster) || strcmp(cluster, connect_name) != 0) {
            at_die("%s has no certificates of the cluster %s", tls_dir, connect_name);
        }
        at_settings_keep_identity(connect_name, tls_dir);
    }

    known             = at_settings_add(&settings, connect_name);
    known->masters[0] = connect_addr;
    known->nmasters   = 1;
    settings.current  = known->name;
    char *path        = at_settings_path("config.json");
    if (!at_settings_write(&settings)) {
        at_die("cannot write %s", path);
    }

    char *own = at_settings_identity(known->name);
    printf("%s is now the current cluster. Commands look for its masters at %s first.\n", known->name, connect_addr);
    printf(own ? "They use your certificate in %s.\n" : "There is no certificate of yours for it, in %s: that works only on this machine.\n", own ? own : path);
    for (size_t i = 0; i < settings.nlogins; i++) {
        printf("The next atlas deploy logs the cluster in to %s.\n", settings.logins[i].registry);
    }
    free(own);
    free(path);
    return 0;
}

/**
 * Makes the commands forget which instance of a cluster they work on, so that
 * the next master that they reach may lead it, as after a new start. See
 * docs/recovery.md.
 * @param cluster  the cluster
 * @return         the exit status
 */
static int forget_instance(const char *cluster) {
    char  why[512];
    char *path = at_settings_instance_file(cluster);
    if (!at_instance_leave(path, why, sizeof why)) {
        at_die("%s", why);
    }

    printf("Commands no longer know which instance of %s it is. The next master that they reach\n"
           "may lead it.\n",
           cluster);
    free(path);
    return 0;
}

/**
 * Lists the clusters that this computer knows, or makes one of those the
 * current cluster.
 * @return  the exit status
 */
static int connect_known(void) {
    at_settings_read(&settings);

    /* A cluster that was named becomes the current one. */
    if (connect_name) {
        known = at_settings_find(&settings, connect_name);
        if (!known) {
            at_die("this computer does not know the cluster %s; say where it is: atlas connect ADDRESS %s", connect_name, connect_name);
        }
        settings.current = known->name;
        if (!at_settings_write(&settings)) {
            at_die("cannot write the settings in your home directory");
        }
    }

    if (connect_leave) {
        return forget_instance(known->name);
    }

    if (!settings.nclusters) {
        printf("This computer knows no cluster. To make one: atlas init NAME YOUR-NAME\n");
    }

    /* The current one is marked with a star. */
    for (size_t i = 0; i < settings.nclusters; i++) {
        const at_known_cluster *k       = &settings.clusters[i];
        int                     current = k == at_settings_current(&settings);
        printf("%s %-20s", current ? "*" : " ", k->name);
        for (size_t m = 0; m < k->nmasters; m++) {
            printf("%s%s", m ? ", " : " ", k->masters[m]);
        }
        printf("%s\n", k->nmasters ? "" : " where it is, is not known yet");
    }
    return 0;
}

/**
 * Reads the arguments of the stop command.
 * @param name  the task, as OWNER/ID
 */
static void parse_stop(const char *name) {
    const char *slash = strchr(name, '/');
    if (!slash || (size_t)(slash - name) > AT_ID_MAX) {
        at_misuse("atlas tasks", "\"%s\" is not a task: write OWNER/ID, such as cli/hello", name);
    }
    memcpy(stop_owner, name, (size_t)(slash - name));
    stop_id = slash + 1;
    command = STOP;
}

/**
 * Reads the services to deploy. The masters do not look at them, so mistakes
 * have to be found here.
 * @param path  the file they are in
 */
static void read_services(const char *path) {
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
    document.data = (const uint8_t *)text;
    document.len  = (uint32_t)len;
}

/**
 * Tells an address from the name of a cluster: an address ends in a port.
 * @param s  either
 * @return   nonzero if it is an address
 */
static int is_address(const char *s) {
    const char *colon = strrchr(s, ':');
    return colon && colon[1] && strspn(colon + 1, "0123456789") == strlen(colon + 1);
}

/**
 * Reads the arguments of the connect command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if they are right
 */
static int parse_connect(int argc, char **argv) {
    static const char *const options[] = { "--tls", "--leave", NULL };
    command                            = CONNECT;

    for (int i = 1; i <= argc; i++) {
        const char *value = i < argc ? argv[i + 1] : NULL;
        if (strcmp(argv[i], "--leave") == 0) {
            connect_leave = 1;
            continue;
        }

        /* The only other option is --tls, which has a value. */
        if (argv[i][0] == '-') {
            if (!value || strcmp(argv[i], "--tls") != 0) {
                at_bad_option(HELP, options, argv[i], value);
            }
            tls_dir = value;
            i++;
            continue;
        }

        /* An address, if it looks like one and there is none yet; or else
         * the name. */
        if (is_address(argv[i]) && !connect_addr) {
            connect_addr = argv[i];
        } else if (!connect_name) {
            connect_name = argv[i];
        } else {
            at_misuse(HELP, "\"%s\" does not belong here: atlas connect takes an address and the name of a cluster", argv[i]);
        }
    }

    if (connect_name && !at_id_valid(connect_name)) {
        at_misuse(HELP, "\"%s\" is neither the address of a master with its port, such as 10.0.0.1:7400, nor the name of a cluster", connect_name);
    }
    if (connect_addr && !connect_name) {
        at_misuse(HELP, "which cluster is at %s? Say its name: atlas connect %s NAME", connect_addr, connect_addr);
    }
    if (connect_leave && (connect_addr || !connect_name)) {
        at_misuse(HELP, "--leave is for a cluster that this computer knows: atlas connect NAME --leave");
    }
    return 1;
}

/**
 * Reads the arguments of the deploy command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if they are right
 */
static int parse_deploy(int argc, char **argv) {
    for (; argc && argv[1][0] == '-'; argc--, argv++) {
        if (strcmp(argv[1], "--no-wait") == 0) {
            no_wait = 1;
        } else if (strcmp(argv[1], "--replace") == 0) {
            replace = 1;
        } else {
            return 0;
        }
    }

    if (argc != 1 && argc != 2) {
        return 0;
    }
    command       = DEPLOY;
    document.name = argc == 2 ? argv[2] : "services";
    read_services(argv[1]);
    return 1;
}

/**
 * Reads the arguments of the logs command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if they are right
 */
static int parse_logs(int argc, char **argv) {
    command = LOGS;
    if (argc == 3 && strcmp(argv[1], "--lines") == 0) {
        int n = atoi(argv[2]);
        if (n < 1 || n > AT_MAX_LOG_LINES) {
            at_misuse(HELP, "--lines must be from 1 to %d", AT_MAX_LOG_LINES);
        }
        log_lines = (uint32_t)n;
        argc -= 2;
        argv += 2;
    }

    logs_name = argv[argc];
    return argc == 1;
}

/**
 * Reads a command that changes nothing.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if it is one, and its arguments are right
 */
static int parse_look(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "nodes") == 0 && argc == 0) {
        command = NODES;
        return 1;
    }
    if (strcmp(name, "tasks") == 0 && (argc == 0 || (argc == 1 && strcmp(argv[1], "--all") == 0))) {
        command  = TASKS;
        show_all = argc;
        return 1;
    }

    if (strcmp(name, "masters") == 0 && argc == 0) {
        command = MASTERS;
        return 1;
    }
    if (strcmp(name, "cert") == 0 && argc && strcmp(argv[1], "blocked") == 0 && (argc == 1 || (argc == 2 && strcmp(argv[2], "--all") == 0))) {
        command  = BLOCKED;
        show_all = argc == 2;
        return 1;
    }

    if (strcmp(name, "managers") == 0 && argc == 0) {
        command = MANAGERS;
        return 1;
    }
    if ((strcmp(name, "services") == 0 || strcmp(name, "status") == 0) && argc <= 1) {
        command       = name[1] == 'e' ? SERVICES : STATUS;
        document.name = argc ? argv[1] : "services";
        return 1;
    }

    if (strcmp(name, "connect") == 0) {
        return parse_connect(argc, argv);
    }
    return strcmp(name, "logs") == 0 && parse_logs(argc, argv);
}

/**
 * Reads a command that changes who belongs to the cluster: its nodes,
 * masters and managers, and which certificates are blocked.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if it is one, and its arguments are right
 */
static int parse_members(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "nodes") == 0 && argc == 2 && strcmp(argv[1], "remove") == 0) {
        command       = REMOVE_NODE;
        document.name = argv[2];
        return 1;
    }

    if (strcmp(name, "nodes") == 0 && (argc == 2 || (argc == 3 && strcmp(argv[3], "--yes") == 0)) && strcmp(argv[1], "trust") == 0) {
        command       = TRUST_NODE;
        document.name = argv[2];
        yes           = argc == 3;
        return 1;
    }

    if (strcmp(name, "masters") == 0 && argc == 2 && strcmp(argv[1], "remove") == 0) {
        command       = REMOVE_MASTER;
        document.name = argv[2];
        return 1;
    }
    if (strcmp(name, "cert") == 0 && argc == 2 && (strcmp(argv[1], "block") == 0 || strcmp(argv[1], "unblock") == 0)) {
        command = BLOCK;
        block   = (at_block){ .id = argv[2], .blocked = argv[1][0] == 'b' };
        return 1;
    }

    if (strcmp(name, "managers") == 0 && argc == 2 && strcmp(argv[1], "remove") == 0) {
        command       = REMOVE_MANAGER;
        document.name = argv[2];
        return 1;
    }
    return 0;
}

/**
 * Reads a command that changes something.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      nonzero if it is one, and its arguments are right
 */
static int parse_act(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "upgrade") == 0) {
        command = UPGRADE;
        at_upgrade_args(argc, argv);
        return 1;
    }

    /* The password is asked for now, before anything is sent. */
    if (strcmp(name, "password") == 0 && argc <= 1) {
        command       = PASSWORD;
        document.name = argc ? argv[1] : "services";
        if (!at_id_valid(document.name)) {
            at_misuse("atlas --help", "\"%s\" is not the ID of a supervisor", document.name);
        }
        document.data = (const uint8_t *)at_ask_password();
        document.len  = (uint32_t)strlen((const char *)document.data);
        return 1;
    }

    if (strcmp(name, "run") == 0) {
        command = RUN;
        parse_run(argc + 1, argv, 1);
        return 1;
    }
    if (strcmp(name, "stop") == 0 && argc == 1) {
        parse_stop(argv[1]);
        return 1;
    }

    if (strcmp(name, "deploy") == 0) {
        return parse_deploy(argc, argv);
    }
    return parse_members(argc, argv);
}

/**
 * Reads the command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
static void parse_command(int argc, char **argv) {
    static const char *const commands[] = { "nodes", "tasks", "masters", "managers", "cert", "services", "status", "logs", "run", "stop", "deploy", "connect", "password", "upgrade", "master", "worker", "manager", "dev" };
    if (argc && strcmp(argv[1], "--help") == 0) {
        print_usage(stdout);
        exit(0);
    }
    if (parse_look(argc, argv) || parse_act(argc, argv)) {
        return;
    }

    /* Not valid: say whether the command exists at all. */
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if (strcmp(argv[0], commands[i]) == 0) {
            at_misuse(HELP, "that is not how to use atlas %s", argv[0]);
        }
    }
    at_misuse(HELP, "there is no command %s", argv[0]);
}

/**
 * Connects to the master, and runs until the command is done.
 */
static void run(void) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };

    char id[32];
    net = at_open_net(tls_dir);
    snprintf(id, sizeof id, "cli-%016llx", (unsigned long long)at_random64());
    at_client_options o = { masters, nmasters, id, AT_ROLE_ADMIN, 0, MAX_BACKOFF_MS, 0, instance_file, leave_how, 0 };
    client              = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("a master's address is not valid; or a master is on another machine, which takes --tls");
    }

    uv_timer_init(at_net_loop(net), &connect_timer);
    uv_timer_start(&connect_timer, on_connect_timeout, CONNECT_MS, 0);
    uv_timer_init(at_net_loop(net), &progress_timer);
    at_ask_open(at_net_loop(net), on_answer);
    at_net_run(net);

    at_ask_close();
    uv_close((uv_handle_t *)&connect_timer, NULL);
    uv_close((uv_handle_t *)&progress_timer, NULL);
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
}

/**
 * Checks whether a part is asked to leave its cluster. What follows "--" is
 * the program that a manager runs, and has its own options.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      nonzero if so
 */
static int asks_to_leave(int argc, char **argv) {
    for (int i = 1; i < argc && strcmp(argv[i], "--") != 0; i++) {
        if (strcmp(argv[i], "--leave") == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Makes a part forget which instance of its cluster it belongs to, so that it
 * can join another. See docs/recovery.md.
 * @param part  the part, whose settings have been read
 * @return      the exit status
 */
static int leave(const char *part) {
    const char *path = at_config_instance_file(part);
    char        why[512];
    if (!path) {
        printf("Without a folder with settings, a manager keeps no instance: there is nothing to leave.\n");
        return 0;
    }

    if (!at_instance_leave(path, why, sizeof why)) {
        at_die("%s", why);
    }
    printf("%s no longer says which instance of the cluster this belongs to. The next master it\n"
           "connects to may lead it.\n",
           path);
    return 0;
}

/**
 * Runs a manager of one's own.
 * @param argc  number of arguments
 * @param argv  "manager", its name or its folder with settings, and the rest
 * @return      the exit status
 */
static int run_manager(int argc, char **argv) {
    const char *help = "atlas manager --help";
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command("manager", argc - 1, argv + 1);
    }
    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        return at_manager_main(argc, argv, NULL);
    }
    at_log_as("manager");
    if (argc < 2 || argv[1][0] == '-') {
        at_misuse(help, "which manager? Such as: atlas manager supervisor, or atlas manager batch -- python batch.py");
    }

    char       *config = at_path_join(argv[1], "config.json");
    const char *folder = at_path_exists(config) ? argv[1] : NULL;
    free(config);
    if (folder) {
        argv = at_config_args("manager", &argc, argv);
    }

    if (asks_to_leave(argc, argv)) {
        return leave("manager");
    }
    if (!folder && !at_id_valid(argv[1])) {
        at_misuse(help, "\"%s\" is not a folder with settings, nor a name for a manager, of small letters, digits, dots and dashes", argv[1]);
    }

    at_install_start();
    at_keeper_child();
    return at_manager_main(argc, argv, folder);
}

/* The main function of a part. */
typedef int part_main(int argc, char **argv);

/* A part that keeps running, and how to start it. */
typedef struct {
    const char *name;
    part_main  *run;
    int         manager; /* its name follows "atlas manager" */
} part_entry;

/**
 * Starts one of the parts that keep running, or makes a folder with settings
 * for it. Only atlas dev has no such folder.
 * @param name     the part
 * @param main_of  its own main function
 * @param argc     number of arguments
 * @param argv     the part's name, and its arguments
 * @return         the exit status
 */
static int start_part(const char *name, part_main *main_of, int argc, char **argv) {
    if (main_of == at_dev_main) {
        return main_of(argc, argv);
    }
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command(name, argc - 1, argv + 1);
    }

    argv = at_config_args(name, &argc, argv);
    if (asks_to_leave(argc, argv)) {
        return leave(name);
    }
    at_install_start();
    at_keeper_child();
    return main_of(argc, argv);
}

/**
 * Runs one of the parts that keep running, if that is what is asked.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status, or -1 if it is another command
 */
static int run_part(int argc, char **argv) {
    static const part_entry parts[] = {
        { "master",     at_master_main,     0 },
        { "worker",     at_worker_main,     0 },
        { "supervisor", at_supervisor_main, 1 },
        { "names",      at_names_main,      1 },
        { "dev",        at_dev_main,        0 },
    };

    int manager = argc > 1 && strcmp(argv[1], "manager") == 0;
    if (manager) { /* its name follows */
        argc--;
        argv++;
    }
    if (manager && (argc < 2 || (strcmp(argv[1], "supervisor") != 0 && strcmp(argv[1], "names") != 0))) {
        return run_manager(argc, argv);
    }

    for (size_t i = 0; argc > 1 && i < sizeof parts / sizeof *parts; i++) {
        if (strcmp(argv[1], parts[i].name) != 0 || manager != parts[i].manager) {
            continue;
        }
        at_log_as(parts[i].name);
        return start_part(parts[i].name, parts[i].run, argc - 1, argv + 1);
    }
    return -1;
}

/**
 * Runs a command.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int main(int argc, char **argv) {
    int part = run_part(argc, argv);
    if (part >= 0) {
        return at_keeper_run(part, argv);
    }

    int i = parse_options(argc, argv);
    if (strcmp(argv[i], "init") == 0) {
        return at_init_command(argc - i - 1, argv + i);
    }

    if (strcmp(argv[i], "version") == 0) {
        at_program_file p;
        at_program_describe(&p);
        printf("Atlas %s, %s\n", p.release, p.platform);
        return 0;
    }
    if (strcmp(argv[i], "recover") == 0) {
        choose_cluster();
        return at_recover_command(argc - i - 1, argv + i, masters, nmasters, tls_dir);
    }

    /* The other commands: connect only changes the settings on this computer,
     * the rest talk to the masters. */
    parse_command(argc - i - 1, argv + i);
    if (command == CONNECT) {
        return connect_addr ? connect_to() : connect_known();
    }
    choose_cluster();
    run();

    at_view_clear(&view);
    at_progress_free(&progress, &services);
    at_services_free(&services);
    at_settings_free(&settings);

    free(log_tasks);
    free((char *)(uintptr_t)document.data);
    free(spec.ports);
    at_mounts_free(spec.mounts, spec.nmounts);
    free(spec.env);
    free(instance_file);
    free(leave_how);
    return status;
}
