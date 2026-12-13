/* atlas recover: makes a master lead a cluster whose masters are lost, as a
 * new instance of it, with a statement that the CA signs. See
 * docs/recovery.md.
 *
 *   census -> the person confirms -> RECOVER -> nodes report -> Enter -> RECOVERED */
#include "cli/commands/recover.h"
#include "cli/ask.h"

#include "atlas/session.h"
#include "core/util.h"
#include "core/view.h"
#include "net/block.h"
#include "net/instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define HELP           "atlas --help"
#define CONNECT_MS     20000
#define MAX_BACKOFF_MS 1000

static enum {
    CENSUS,    /* asking what the master knows */
    CONFIRM,   /* waiting for the person's answer */
    RECOVER,   /* the statement is sent, or is to be */
    WATCH,     /* nodes report; waiting for Enter */
    RECOVERED, /* that the recovery is done is sent, or is to be */
    OVER
} phase;

static at_net    *net;
static at_client *client;
static uv_timer_t connect_timer;
static int        yes, done;
static char      *ca;
static int        status = 1;
static at_view    view;
static int        synced;

static uint8_t     signature[AT_MAX_SIGNATURE];
static at_recovery statement;
static at_buf      recover_msg; /* RECOVER: the statement, with the block history */
static char        cluster_name[AT_ID_MAX + 1];
static char        address[AT_ADDR_MAX + 1]; /* of the master, to print */

/**
 * Ends the program.
 * @param code  the exit status
 */
static void finish(int code) {
    status = code;
    phase  = OVER;
    at_net_stop(net);
}

/**
 * Sends a message to the master, if it is there; otherwise on_ready sends it.
 * @param type  the message type
 * @param b     the message
 */
static void send_now(uint16_t type, const at_buf *b) {
    at_client_send(client, type, 0, b);
}

/* ---- the census ---- */

/**
 * Names what a worker's instance has to do with the one to follow.
 * @param w  the worker
 * @return   the words
 */
static const char *reported_name(const at_census_worker *w) {
    return w->reported == AT_REPORTED_ON_CHAIN ? "" : w->reported == AT_REPORTED_NONE ? "no instance"
                                                                                      : "another instance";
}

/**
 * Prints the workers that reported, in one group.
 * @param m         the census
 * @param reported  which group, an at_reported
 * @param title     what to print above it
 * @return          how many there were
 */
static size_t print_group(const at_census *m, int reported, const char *title) {
    size_t n = 0;
    for (uint32_t i = 0; i < m->nworkers; i++) {
        const at_census_worker *w = &m->workers[i];
        if (w->reported != reported) {
            continue;
        }

        printf("%s", n++ ? "" : title);
        if (w->instance) {
            printf("  %-20s instance %016llx, generation %llu   %u containers\n", w->node, (unsigned long long)w->instance, (unsigned long long)w->generation, (unsigned)w->containers);
        } else {
            printf("  %-20s %-38s %u containers\n", w->node, reported_name(w), (unsigned)w->containers);
        }
    }
    return n;
}

/**
 * Prints the machines that have not reported.
 * @param m  the census
 */
static void print_missing(const at_census *m) {
    if (!m->journal) {
        printf("%s has no journal, so it cannot tell which machines did not report.\n", address);
        return;
    }
    if (!m->nmissing) {
        printf("Every machine in its journal reported.\n");
    } else {
        printf("Machines in its journal that did not report:\n");
    }
    for (uint32_t i = 0; i < m->nmissing; i++) {
        printf("  %s\n", m->missing[i]);
    }
}

/**
 * Prints what the census found, for a master that no master leads.
 * @param m  the census
 */
static void print_census(const at_census *m) {
    print_group(m, AT_REPORTED_ON_CHAIN, "Workers that reached it:\n");
    size_t none = print_group(m, AT_REPORTED_NONE, "Workers that reached it but cannot show where they come from:\n");
    print_group(m, AT_REPORTED_OTHER, "Workers that reached it, of another instance:\n");
    print_missing(m);
    if (none) {
        printf("\nWorkers that cannot show where they come from are not trusted: their containers are\n"
               "not taken over, and their nodes do not count as up.\n");
    }
}

/**
 * Makes the statement that a recovery following an instance is, and signs it
 * with the CA's key.
 * @param m  the census
 */
static void make_statement(const at_census *m) {
    statement.cluster    = cluster_name;
    statement.generation = m->follow_generation + 1;
    statement.previous   = m->follow;
    statement.made       = (uint64_t)time(NULL);

    /* A random instance, never 0 nor the one it follows. */
    do {
        statement.instance = at_random64();
    } while (!statement.instance || statement.instance == m->follow);

    /* The statement holds a hash of the blocks, and the CA signs it. */
    if (!at_block_set_hash(&m->history, statement.blocks) || !at_recovery_sign(&statement, ca, signature)) {
        at_die("cannot sign with the CA's key in %s", ca);
    }

    /* The master takes the history as it is: the one that was shown. */
    at_recover r    = { statement, m->history };
    recover_msg.len = 0;
    if (at_encode_recover(&recover_msg, &r) != AT_OK) {
        at_die("cannot encode the statement");
    }
}

/**
 * Sends the statement.
 */
static void send_statement(void) {
    phase = RECOVER;
    send_now(AT_MSG_RECOVER, &recover_msg);
}

/**
 * Prints the blocks that a recovery starts from: which IDs end up blocked.
 * @param m  the census
 */
static void print_history(const at_census *m) {
    size_t blocked = 0;
    printf("\nIt starts from %u blocks of certificates that workers and its journal kept. Blocked:", (unsigned)m->records);
    for (uint32_t i = 0; i < m->history.nblocks; i++) {
        if (m->history.blocks[i].blocked) {
            printf(" %s", m->history.blocks[i].id);
            blocked++;
        }
    }
    printf("%s\n", blocked ? "" : " none");
}

/**
 * Asks the person whether every machine that did not report, and every old
 * master, is off; or takes --yes for that.
 */
static void confirm(void) {
    printf("\nEvery machine not listed above must be switched off, or unable to reach the old masters.\n"
           "So must the old masters themselves. Atlas cannot check either. ");
    if (yes) {
        printf("You said that it is so.\n");
        send_statement();
        return;
    }

    printf("Is that so? ");
    phase = CONFIRM;
    at_ask();
}

/**
 * Handles the census of a master that no master leads.
 * @param m  the census
 */
static void lost(const at_census *m) {
    if (done) {
        printf("%s does not lead the cluster, and nothing is being recovered.\n", address);
        finish(1);
        return;
    }

    print_census(m);
    if (!m->follow) {
        printf("\nNo recovery is possible: %s.\n", m->why);
        finish(1);
        return;
    }

    print_history(m);
    make_statement(m);
    confirm();
}

/* ---- watching the nodes come back ---- */

/**
 * Tells the person that claims are refused until they say so.
 */
static void wait_for_enter(void) {
    phase = WATCH;
    printf("Claims are refused until you press Enter. Machines that report now:\n");
    at_buf none = { 0 };
    send_now(AT_MSG_WATCH, &none);
    at_ask();
}

/**
 * Prints a node that is up, with how many tasks it has.
 * @param n  the node
 */
static void print_up(const at_view_node *n) {
    size_t tasks = 0;
    for (size_t i = 0; i < view.ntasks; i++) {
        tasks += strcmp(view.tasks[i]->info.node, n->info.id) == 0;
    }
    printf("  %s up, %zu tasks\n", n->info.id, tasks);
    fflush(stdout);
}

/**
 * Handles a node or a task that the master tells of. A node is printed when it
 * comes up; those that are up already once all is known.
 * @param f  the message
 */
static void got_change(const at_frame *f) {
    if (f->type == AT_MSG_TASK) {
        at_view_got_task(&view, f);
        return;
    }

    /* Now all is known: print the nodes that are up already. */
    if (f->type == AT_MSG_SYNCED) {
        synced = 1;
        for (size_t i = 0; i < view.nnodes; i++) {
            if (view.nodes[i]->info.status == AT_NODE_UP) {
                print_up(view.nodes[i]);
            }
        }
        return;
    }

    /* A node: whether it was up before this message. */
    const at_view_node *before = NULL;
    at_arena            arena  = { 0 };
    at_node_info        m;
    if (at_decode_node_info(&arena, f->data, f->len, &m) == AT_OK) {
        before = at_view_find_node(&view, m.id);
    }
    int was_up = before && before->info.status == AT_NODE_UP;
    at_arena_free(&arena);

    const at_view_node *n = at_view_got_node(&view, f);
    if (synced && n && n->info.status == AT_NODE_UP && !was_up) {
        print_up(n);
    }
}

/**
 * Says that the recovery is done: claims are accepted again.
 */
static void send_done(void) {
    at_buf none = { 0 };
    phase       = RECOVERED;
    send_now(AT_MSG_RECOVERED, &none);
}

/* ---- the master's answers ---- */

/**
 * Goes on as the master's census says: with a recovery if the cluster is
 * lost, or with the one that it is in.
 * @param m  the census
 */
static void follow_census(const at_census *m) {
    if (m->state == AT_CENSUS_LOST) {
        lost(m);
        return;
    }
    if (m->state == AT_CENSUS_FOLLOWS) {
        printf("%s follows the master that leads%s%s: the cluster is not lost.\n", address, *m->leader ? ", at " : "", m->leader);
        finish(1);
        return;
    }

    if (m->state == AT_CENSUS_LEADS) {
        printf("%s leads instance %016llx, generation %llu, and is not recovering: there is nothing to do.\n", address, (unsigned long long)m->instance, (unsigned long long)m->generation);
        finish(done ? 0 : 1);
        return;
    }

    /* It leads an instance that is being recovered. */
    if (done) {
        send_done();
        return;
    }
    printf("%s leads instance %016llx of cluster %s, generation %llu, which is recovering.\n", address, (unsigned long long)m->instance, cluster_name, (unsigned long long)m->generation);
    wait_for_enter();
}

/**
 * Handles the master's census.
 * @param f  the message
 */
static void got_census(const at_frame *f) {
    at_arena  arena = { 0 };
    at_census m;
    if (at_decode_census(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("the master's answer is not valid");
    }

    uv_timer_stop(&connect_timer);
    follow_census(&m);
    at_arena_free(&arena);
}

/**
 * Handles the master's answer to the statement, or to the word that the
 * recovery is done.
 * @param f  the message
 */
static void got_result(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result m;
    if (at_decode_master_result(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("the master's answer is not valid");
    }

    if (!m.ok) {
        printf("%s refused: %s\n", address, m.message);
        finish(1);
    } else if (f->type == AT_MSG_RECOVERED) {
        printf("The recovery is done: claims are accepted again.\n");
        finish(0);
    } else {
        printf("%s leads instance %016llx of cluster %s, generation %llu.\n", address, (unsigned long long)statement.instance, cluster_name, (unsigned long long)statement.generation);
        wait_for_enter();
    }

    at_arena_free(&arena);
}

/**
 * Handles what the person typed: the answer to the question, or Enter.
 * @param line  the line, or NULL at the end of the input
 */
static void on_typed(const char *line) {
    if (phase == CONFIRM && line && strncmp(line, "yes", 3) == 0) {
        send_statement();
        return;
    }
    if (phase == CONFIRM) {
        printf("%sNothing was done.\n", line ? "" : "\n");
        finish(1);
        return;
    }

    /* Enter ends the recovery; the end of the input leaves it as it is. */
    if (phase == WATCH && line) {
        send_done();
        return;
    }
    if (phase == WATCH) {
        printf("Claims stay refused until: atlas recover --done\n");
        finish(0);
    }
}

/* ---- the session ---- */

/**
 * Called after every connect: asks again for what is not known yet.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)c;
    (void)ctx;
    at_buf none = { 0 };

    if (phase == CENSUS) {
        send_now(AT_MSG_CENSUS, &none);
        return;
    }
    if (phase == RECOVER) {
        send_statement();
        return;
    }

    /* The master tells all again, so the view starts empty. */
    if (phase == WATCH) {
        at_view_clear(&view);
        synced = 0;
        send_now(AT_MSG_WATCH, &none);
        return;
    }
    if (phase == RECOVERED) {
        send_done();
    }
}

/**
 * Handles a message from the master.
 * @param c    the session
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    if (f->type == AT_MSG_CENSUS && phase == CENSUS) {
        got_census(f);
    } else if ((f->type == AT_MSG_RECOVER && phase == RECOVER) || (f->type == AT_MSG_RECOVERED && phase == RECOVERED)) {
        got_result(f);
    } else if (phase == WATCH && (f->type == AT_MSG_NODE || f->type == AT_MSG_TASK || f->type == AT_MSG_SYNCED)) {
        got_change(f);
    }
}

/**
 * Called when the connection is lost: the client connects again, and
 * on_ready asks again. A statement may have been taken already: then the
 * master answers that it leads.
 * @param c       the session
 * @param reason  why
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    if (reason != AT_CLOSE_SHUTDOWN && phase != OVER) {
        fprintf(stderr, "lost the master; reconnecting\n");
    }
    if (phase == RECOVER) {
        phase = CENSUS; /* it may have taken the statement, or not */
    }
}

/**
 * Called when the master refuses us.
 * @param c        the session
 * @param code     an at_reject_code
 * @param message  why
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    fprintf(stderr, "%s refused this: %s\n", address, message);
    finish(1);
}

/**
 * Gives up on reaching the master.
 * @param t  the timer
 */
static void on_connect_timeout(uv_timer_t *t) {
    (void)t;
    fprintf(stderr, "cannot reach %s\n", address);
    finish(1);
}

/* ---- running ---- */

/**
 * Reads the arguments.
 * @param argc  number of arguments after "recover"
 * @param argv  "recover", and the arguments
 * @return      the master's address, or NULL
 */
static const char *parse(int argc, char **argv) {
    const char *addr = NULL;

    for (int i = 1; i <= argc; i++) {
        if (strcmp(argv[i], "--yes") == 0) {
            yes = 1;
        } else if (strcmp(argv[i], "--done") == 0) {
            done = 1;
        } else if (!addr && argv[i][0] != '-' && at_addr_valid(argv[i])) {
            addr = argv[i];
        } else {
            at_misuse(HELP, "atlas recover takes the address of the master to lead, such as: atlas recover 10.0.0.5:7400");
        }
    }

    if (!addr && !done) {
        at_misuse(HELP, "which master is to lead? Such as: atlas recover 10.0.0.5:7400");
    }
    return addr;
}

/**
 * Connects to the master, and runs until it is done.
 * @param masters   where to look for it
 * @param nmasters  how many
 * @param tls_dir   our certificates
 */
static void run(const char *const *masters, size_t nmasters, const char *tls_dir) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };
    char                            id[32];
    net = at_open_net(tls_dir);
    snprintf(id, sizeof id, "cli-%016llx", (unsigned long long)at_random64());
    snprintf(cluster_name, sizeof cluster_name, "%s", at_net_cluster(net));

    /* The master may have no instance yet, or a new one: we check none. */
    at_client_options o = { masters, nmasters, id, AT_ROLE_ADMIN, 0, MAX_BACKOFF_MS, 0, NULL, NULL, 1 };
    client              = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("the master's address is not valid; or the master is on another machine, which takes --tls");
    }
    at_ask_open(at_net_loop(net), on_typed);
    uv_timer_init(at_net_loop(net), &connect_timer);
    uv_timer_start(&connect_timer, on_connect_timeout, CONNECT_MS, 0);
    at_net_run(net);

    uv_close((uv_handle_t *)&connect_timer, NULL);
    at_ask_close();
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
}

/**
 * Runs atlas recover.
 * @param argc      number of arguments after its name
 * @param argv      "recover", and the arguments
 * @param masters   the masters of the current cluster, for --done
 * @param nmasters  how many
 * @param tls_dir   our certificates
 * @return          the exit status
 */
int at_recover_command(int argc, char **argv, const char *const *masters, size_t nmasters, const char *tls_dir) {
    const char *addr     = parse(argc, argv);
    at_settings settings = { 0 };
    at_settings_read(&settings);
    if (!done) {
        ca = at_settings_ca(&settings, HELP);
    }

    /* The master that was named; without one, those of the current
     * cluster. */
    snprintf(address, sizeof address, "%s", addr ? addr : "the master");
    if (addr) {
        masters  = &addr;
        nmasters = 1;
    }
    run(masters, nmasters, tls_dir);

    at_view_clear(&view);
    at_buf_free(&recover_msg);
    at_settings_free(&settings);
    free(ca);
    return status;
}
