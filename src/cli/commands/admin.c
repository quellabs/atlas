#include "cli/commands/admin.h"

#include "cli/current.h"
#include "core/util.h"

#include <stdio.h>
#include <uv.h>

#define MAX_BACKOFF_MS 1000

static const at_command *command;
static at_net           *net;
static at_client        *client;
static at_view           view;
static int               synced;
static int               status = 1;
static uv_timer_t        deadline, ticker;
static const char       *deadline_why; /* or NULL: the master cannot be reached */
static at_tick_cb        tick;

/**
 * Ends the command, once the loop has come round.
 * @param code  the exit status
 */
void at_admin_finish(int code) {
    status = code;
    at_net_stop(net);
}

/**
 * Tells the session with the master.
 * @return  the session
 */
at_client *at_admin_client(void) {
    return client;
}

/**
 * Tells the network, which knows the cluster and the certificates.
 * @return  the network
 */
at_net *at_admin_net(void) {
    return net;
}

/**
 * Tells what the master has said about the cluster.
 * @return  the view
 */
at_view *at_admin_view(void) {
    return &view;
}

/**
 * Tells whether the view is complete: the master has sent all it knows.
 * @return  nonzero if it is
 */
int at_admin_synced(void) {
    return synced;
}

/**
 * Tells the time of the loop.
 * @return  in milliseconds
 */
uint64_t at_admin_now(void) {
    return uv_now(at_net_loop(net));
}

/**
 * Asks the master for the state of the cluster, and for every change to it.
 * @param c  the session
 */
void at_admin_watch(at_client *c) {
    at_buf empty = { 0 };
    at_client_send(c, AT_MSG_WATCH, 0, &empty);
}

/**
 * Reads how something that the command asked for went. Exits if the message
 * is not valid.
 * @param f      the message
 * @param arena  owns what is read
 * @return       how it went
 */
at_master_result at_admin_result(const at_frame *f, at_arena *arena) {
    at_master_result r;
    if (at_decode_master_result(arena, f->data, f->len, &r) != AT_OK) {
        at_die("bad message from the master");
    }
    return r;
}

/**
 * Sends a message with a description of services, or another document.
 * @param type  the message type
 * @param m     the document
 */
void at_admin_send_document(uint16_t type, const at_document *m) {
    at_buf b = { 0 };
    if (at_encode_document(&b, m) != AT_OK) {
        at_misuse(AT_HELP, "\"%s\" is not a valid ID", m->name);
    }
    at_client_send(client, type, 1, &b);
    at_buf_free(&b);
}

/**
 * Sends a message that only names something: a node, a manager, a master.
 * @param type  the message type
 * @param name  its ID
 */
void at_admin_send_name(uint16_t type, const char *name) {
    at_document m = { name, NULL, 0 };
    at_admin_send_document(type, &m);
}

/**
 * Gives up when the deadline has passed, and says why.
 * @param t  the timer
 */
static void on_deadline(uv_timer_t *t) {
    (void)t;
    if (deadline_why) {
        fprintf(stderr, "%s\n", deadline_why);
        at_admin_finish(1);
        return;
    }

    size_t             n;
    const char *const *masters = at_current_masters(&n);
    fprintf(stderr, "cannot reach a master that leads, at");
    for (size_t i = 0; i < n; i++) {
        fprintf(stderr, "%s %s", i ? "," : "", masters[i]);
    }
    fprintf(stderr, "\nTo use another cluster: atlas cluster NAME\n");
    at_admin_finish(1);
}

/**
 * Gives up unless something happens within a while: an answer, or a connect.
 * @param ms   how long to wait
 * @param why  what to say then, or NULL if it is that no master can be reached
 */
void at_admin_deadline(uint64_t ms, const char *why) {
    deadline_why = why;
    uv_timer_start(&deadline, on_deadline, ms, 0);
}

/**
 * Waits for as long as it takes.
 */
void at_admin_no_deadline(void) {
    uv_timer_stop(&deadline);
}

/**
 * Calls the command's tick.
 * @param t  the timer
 */
static void on_tick(uv_timer_t *t) {
    (void)t;
    tick();
}

/**
 * Calls a function of the command over and over.
 * @param first  after how many milliseconds the first time
 * @param every  after how many milliseconds again
 * @param cb     the function
 */
void at_admin_every(uint64_t first, uint64_t every, at_tick_cb cb) {
    tick = cb;
    uv_timer_start(&ticker, on_tick, first, every);
}

/**
 * Tells whether a function is called over and over.
 * @return  nonzero if one is
 */
int at_admin_ticking(void) {
    return uv_is_active((uv_handle_t *)&ticker);
}

/**
 * Called after every connect: the command asks for what it needs.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_admin_no_deadline();
    command->ready(c);
}

/**
 * Remembers what the master says about a task, and tells the command once the
 * view is complete.
 * @param f  the message
 */
static void got_task(const at_frame *f) {
    const at_view_task *t = at_view_got_task(&view, f);
    if (!t) {
        at_die("bad message from the master");
    }
    if (synced && command->task) {
        command->task(t);
    }
}

/**
 * Handles a message from the master. The state of the cluster is kept here;
 * the rest is the command's.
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
        return;

    case AT_MSG_TASK:
        got_task(f);
        return;

    case AT_MSG_SYNCED:
        synced = 1;
        if (command->synced) {
            command->synced();
        }
        return;

    default:
        if (command->message) {
            command->message(f);
        }
        return;
    }
}

/**
 * Called when the connection to the master is lost. Whether that ends the
 * command is up to the command.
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
    int lost = command->lost ? command->lost() : AT_ADMIN_GIVE_UP;
    if (lost == AT_ADMIN_WAIT) {
        return;
    }

    /* The view is sent again in whole after the next connect. */
    if (lost == AT_ADMIN_RECONNECT) {
        synced = 0;
        at_view_clear(&view);
        fprintf(stderr, "lost the master; reconnecting\n");
        return;
    }
    fprintf(stderr, "lost the master; the request may or may not have taken effect\n");
    at_admin_finish(1);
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
    at_admin_finish(1);
}

/**
 * Starts the session with the masters of the chosen cluster.
 */
static void start(void) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal, NULL };
    size_t                          n;
    const char *const              *masters = at_current_masters(&n);
    char                            id[32];
    net = at_open_net(at_current_tls_dir());

    /* A new name every time: commands may run side by side. */
    snprintf(id, sizeof id, "cli-%016llx", (unsigned long long)at_random64());
    at_client_options o = { .masters = masters, .nmasters = n, .id = id, .role = AT_ROLE_ADMIN, .max_backoff_ms = MAX_BACKOFF_MS, .instance_file = at_current_instance_file(), .leave = at_current_leave_how() };
    client              = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("a master's address is not valid; or a master is on another machine, which takes your certificate: atlas cluster NAME --master ADDRESS --tls DIR");
    }
}

/**
 * Connects to the master, and runs a command until it finishes.
 * @param cmd  the command
 * @return     its exit status
 */
int at_admin_run(const at_command *cmd) {
    command = cmd;
    start();

    /* No master that leads may be found; the person may have to answer. */
    uv_loop_t *loop = at_net_loop(net);
    uv_timer_init(loop, &deadline);
    uv_timer_init(loop, &ticker);
    at_admin_deadline(AT_ADMIN_CONNECT_MS, NULL);
    if (cmd->answer) {
        at_ask_open(loop, cmd->answer);
    }
    at_net_run(net);

    if (cmd->answer) {
        at_ask_close();
    }
    uv_close((uv_handle_t *)&deadline, NULL);
    uv_close((uv_handle_t *)&ticker, NULL);
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);

    at_view_clear(&view);
    if (cmd->done) {
        cmd->done();
    }
    return status;
}
