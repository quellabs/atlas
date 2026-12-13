/* atlas manager NAME -- PROGRAM: runs a manager of one's own, a program in any
 * language. It exchanges lines of JSON with it (see lines.h), and takes the
 * rest off its hands: TLS, finding the leader, epochs and reconnecting. */
#include "atlas/session.h"
#include "cli/programs.h"
#include "manager/common.h"
#include "core/util.h"
#include "manager/lines.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/updater.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define READ_MS     2000                  /* for what it wrote last to arrive */
#define STOP_MS     5000                  /* for the program to stop by itself */
#define LINE_LIMIT  (4u * 1024u * 1024u)  /* of a line that it writes */
#define QUEUE_LIMIT (64u * 1024u * 1024u) /* of what it has yet to read */

static at_net     *net;
static at_client  *client;
static const char *id;
static const char *cluster; /* its name, from the CA */
static const char *tls_dir;
static int         synced; /* the program knows everything, so it may ask for things */
static int         exit_status;

/* The program. */
static char       **command; /* with its arguments, and NULL at the end */
static const char  *folder;  /* with our settings, or NULL */
static const char  *runs_in; /* the same, if the program is from there */
static uv_process_t process;
static uv_pipe_t    to_program, from_program;
static uv_timer_t   stop_timer;
static int          started, running;
static int          stopping;
static int          all_read;      /* it will not write anything any more */
static uint64_t     reading_since; /* when the program ended, or when we could listen to it again */
static at_buf       input;         /* what it has written, as far as it has not been handled */

/* A claim that has not been answered yet. */
typedef struct {
    uint64_t seq;
    char    *id; /* what the program calls it, as JSON */
    at_buf   message;
} pending;

static pending *claims;
static size_t   nclaims;

static char asked_log[AT_ID_MAX + 1]; /* the task whose output we wait for, or "" */

static void stop(int status);

/* ---- telling the program ---- */

/* Text on its way to the program. */
typedef struct {
    uv_write_t req;
    at_buf     text;
} sending;

/**
 * Called when the program has got a text. If it has not, it has ended.
 * @param req     the request
 * @param status  negative if it was not written
 */
static void on_sent(uv_write_t *req, int status) {
    sending *s = req->data;
    (void)status;
    at_buf_free(&s->text);
    free(s);
}

/**
 * Sends lines to the program.
 * @param lines  the lines, which are freed later
 */
static void tell_program(at_buf lines) {
    if (!running || stopping) {
        at_buf_free(&lines);
        return;
    }
    if (uv_stream_get_write_queue_size((uv_stream_t *)&to_program) > QUEUE_LIMIT) {
        at_die("%s does not read what it is told", command[0]);
    }

    sending *s   = at_xcalloc(1, sizeof *s);
    s->text      = lines;
    s->req.data  = s;
    uv_buf_t buf = uv_buf_init((char *)s->text.data, (unsigned)s->text.len);
    if (uv_write(&s->req, (uv_stream_t *)&to_program, &buf, 1, on_sent) != 0) {
        on_sent(&s->req, -1);
    }
}

/**
 * Tells the program that it has made a mistake, and whoever reads the log.
 * @param what  the mistake
 */
static void tell_mistake(const char *what) {
    at_buf b = { 0 };
    at_log("%s made a mistake: %s", command[0], what);
    at_line_text(&b, "error", what, strlen(what));
    tell_program(b);
}

/**
 * Tells the program what became of its request for a task's output.
 * @param ok    whether there is any
 * @param text  the output, or why there is none
 * @param len   its length
 */
static void tell_log(int ok, const void *text, size_t len) {
    at_buf b = { 0 };
    if (!asked_log[0]) {
        return;
    }
    at_line_log(&b, asked_log, ok, text, len);
    asked_log[0] = 0;
    tell_program(b);
}

/* ---- claims ---- */

/**
 * Forgets a claim.
 * @param i  its number
 */
static void forget_claim(size_t i) {
    free(claims[i].id);
    at_buf_free(&claims[i].message);
    claims[i] = claims[--nclaims];
}

/**
 * Tells the program that a claim cannot even be made.
 * @param claim_id  the claim's ID, as JSON
 * @param why       the reason
 */
static void refuse_claim(const char *claim_id, const char *why) {
    at_buf b = { 0 };
    at_log("a claim is not valid: %s", why);
    at_line_claim(&b, claim_id, "invalid", NULL, why);
    tell_program(b);
}

/**
 * Sends a claim. It is kept until it has been answered, as the connection may
 * be lost before that.
 * @param a  what the program asked
 */
static void send_claim(at_ask *a) {
    pending p    = { at_random64() | 1, NULL, { 0 } };
    a->claim.seq = p.seq;
    if (at_encode_claim(&p.message, &a->claim) != AT_OK || p.message.len > AT_MAX_RECORD) {
        refuse_claim(a->id, "it is too large");
        at_buf_free(&p.message);
        return;
    }

    p.id              = a->id;
    a->id             = NULL;
    claims            = at_xrealloc(claims, (nclaims + 1) * sizeof *claims);
    claims[nclaims++] = p;
    at_client_send(client, AT_MSG_CLAIM, p.seq, &p.message);
}

/**
 * Sends the claims again that have not been answered. If one was accepted
 * before, nothing happens.
 */
static void resend_claims(void) {
    for (size_t i = 0; i < nclaims; i++) {
        at_client_send(client, AT_MSG_CLAIM, claims[i].seq, &claims[i].message);
    }
}

/**
 * Finds the task that an answer is about.
 * @param r      the answer
 * @param claim  what it answers
 * @return       the task's ID, or NULL if it is not about one in particular
 */
static const char *task_in(const at_claim_result *r, const at_claim *claim) {
    int one = r->code != AT_CLAIM_ACCEPTED && r->code != AT_CLAIM_CONDITION && r->code != AT_CLAIM_FENCED && r->code != AT_CLAIM_UNSEEN && r->code != AT_CLAIM_RECOVERING;
    return one && r->index < claim->nplacements ? claim->placements[r->index].task.id : NULL;
}

/**
 * Tells the program what became of one of its claims, and forgets the claim.
 * @param i  the claim's number
 * @param r  the answer
 */
static void tell_answer(size_t i, const at_claim_result *r) {
    at_arena arena = { 0 };
    at_claim claim;
    at_buf   b = { 0 };
    if (at_decode_claim(&arena, claims[i].message.data, claims[i].message.len, &claim) == AT_OK) {
        at_line_claim(&b, claims[i].id, at_claim_reason(r->code), task_in(r, &claim), r->message);
        tell_program(b);
    }
    at_arena_free(&arena);
    forget_claim(i);
}

/**
 * Handles the answer to a claim.
 * @param r  the answer
 */
static void on_result(const at_claim_result *r) {
    /* Find the claim that it answers, if we still have it. */
    size_t i = 0;
    while (i < nclaims && claims[i].seq != r->seq) {
        i++;
    }
    if (i < nclaims) {
        tell_answer(i, r);
    }

    if (r->code == AT_CLAIM_FENCED) {
        at_log("a newer instance has taken over");
        stop(1);
    }
}

/* ---- what the program asks ---- */

/**
 * Sends a message about one of our tasks.
 * @param type  the message type
 * @param task  the task's ID
 */
static void send_ref(uint16_t type, const char *task) {
    at_task_ref ref = { id, task };
    at_buf      b   = { 0 };
    if (at_encode_task_ref(&b, &ref) == AT_OK) {
        at_client_send(client, type, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Asks for what a task has written; one at a time, as the answer does not say
 * which it is about.
 * @param a  what the program asked
 */
static void ask_log(const at_ask *a) {
    static const char busy[] = "ask for one at a time";
    at_buf            b      = { 0 };
    if (asked_log[0]) {
        at_line_log(&b, a->text, 0, busy, sizeof busy - 1);
        tell_program(b);
        return;
    }

    at_log_request m = {
        { id, a->text },
        a->lines
    };
    snprintf(asked_log, sizeof asked_log, "%s", a->text);
    if (at_encode_log_request(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_LOGS, 1, &b);
    }
    at_buf_free(&b);
}

/**
 * Stores the document of this manager.
 * @param a  what the program asked
 */
static void send_document(const at_ask *a) {
    at_document m = { id, (const uint8_t *)a->text, (uint32_t)a->len };
    at_buf      b = { 0 };
    if (at_encode_document(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_DOCUMENT_SET, 1, &b);
    }
    at_buf_free(&b);
}

/**
 * Does what the program asks.
 * @param a  what it asks
 */
static void carry_out(at_ask *a) {
    switch (a->kind) {
    case AT_ASK_CLAIM:
        send_claim(a);
        break;

    case AT_ASK_STOP:
        send_ref(AT_MSG_TASK_STOP, a->text);
        break;
    case AT_ASK_SEEN:
        send_ref(AT_MSG_TASK_SEEN, a->text);
        break;

    case AT_ASK_LOG:
        ask_log(a);
        break;
    default:
        send_document(a);
    }
}

/**
 * Handles a line that the program has written.
 * @param text  the line
 * @param len   its length
 */
static void handle_line(const char *text, size_t len) {
    at_ask a;
    while (len && strchr(" \t\r", text[len - 1])) {
        len--;
    }
    if (!len) {
        return;
    }

    if (at_ask_parse(&a, text, len)) {
        carry_out(&a);
    } else if (a.id) {
        refuse_claim(a.id, a.error);
    } else {
        tell_mistake(a.error);
    }
    at_ask_free(&a);
}

/**
 * Handles the lines that the program has written; not while we are
 * disconnected, so that it need not know about that.
 */
static void handle_lines(void) {
    size_t done = 0;
    while (synced && done < input.len) {
        const char *line = (const char *)input.data + done;
        const char *end  = memchr(line, '\n', input.len - done);
        if (!end) {
            break;
        }
        handle_line(line, (size_t)(end - line));
        done += (size_t)(end - line) + 1;
    }

    if (done) {
        memmove(input.data, input.data + done, input.len - done);
        input.len -= done;
    }
}

/* ---- the program ---- */

/**
 * Provides room for what the program writes.
 * @param h     the pipe
 * @param size  how much libuv would like
 * @param buf   set to the room
 */
static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    static char room[65536];
    (void)h;
    (void)size;
    *buf = uv_buf_init(room, sizeof room);
}

/**
 * Called when the program has written something.
 * @param s    the pipe
 * @param n    how much, or an error
 * @param buf  what
 */
static void on_read(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    if (n > 0) {
        at_buf_add(&input, buf->base, (size_t)n);
    } else if (n < 0) {
        uv_read_stop(s);
        at_buf_add(&input, "\n", 1); /* the last line may lack it */
        all_read = 1;
    }

    handle_lines();
    if (synced && input.len > LINE_LIMIT) {
        at_die("%s has written a line that is too long", command[0]);
    }
}

/**
 * Starts or stops listening to the program. While we do not, it can only
 * write a little before it has to wait.
 */
static void listen_to_program(void) {
    if (!started || all_read) {
        return;
    }
    if (synced) {
        uv_read_start((uv_stream_t *)&from_program, on_room, on_read);
    } else {
        uv_read_stop((uv_stream_t *)&from_program);
    }
}

/**
 * Called when the program has ended.
 * @param p       its process
 * @param status  its exit status
 * @param sig     the signal that ended it, or 0
 */
static void on_ended(uv_process_t *p, int64_t status, int sig) {
    running = 0;
    uv_timer_stop(&stop_timer);
    uv_close((uv_handle_t *)p, NULL);
    if (stopping) {
        at_net_stop(net);
        return;
    }

    /* The keeper would take this one for something else. */
    exit_status   = sig ? 128 + sig : status == AT_EXIT_UPGRADE ? 1
                                                                : (int)status;
    reading_since = uv_now(at_net_loop(net));
    at_log("%s has ended, with %d", command[0], exit_status);
}

/**
 * Called when the program takes too long to stop.
 * @param timer  the timer
 */
static void on_stop_timeout(uv_timer_t *timer) {
    (void)timer;
    uv_process_kill(&process, SIGKILL);
}

/**
 * Stops the program, and then Atlas. What it started keeps running.
 * @param status  our exit status
 */
static void stop(int status) {
    if (stopping) {
        return;
    }
    stopping    = 1;
    exit_status = status;
    if (!running) {
        at_net_stop(net);
        return;
    }

    /* The end of its input tells it to stop. */
    uv_close((uv_handle_t *)&to_program, NULL);
#ifndef _WIN32 /* there it would end at once */
    uv_process_kill(&process, SIGTERM);
#endif
    uv_timer_start(&stop_timer, on_stop_timeout, STOP_MS, 0);
}

/**
 * Starts the program. Exits if it cannot.
 */
static void start_program(void) {
    uv_loop_t *loop = at_net_loop(net);
    uv_pipe_init(loop, &to_program, 0);
    uv_pipe_init(loop, &from_program, 0);
    uv_timer_init(loop, &stop_timer);

    /* The program reads what we tell it on its input, writes to us on its
     * output, and shares our errors. */
    uv_stdio_container_t stdio[3] = { 0 };
    stdio[0].flags                = UV_CREATE_PIPE | UV_READABLE_PIPE;
    stdio[0].data.stream          = (uv_stream_t *)&to_program;
    stdio[1].flags                = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream          = (uv_stream_t *)&from_program;
    stdio[2].flags                = UV_INHERIT_FD;
    stdio[2].data.fd              = 2;

    /* Otherwise Python would keep what it prints to itself for a while. */
    uv_os_setenv("PYTHONUNBUFFERED", "1");

    uv_process_options_t o = { .exit_cb = on_ended, .file = command[0], .args = command, .cwd = runs_in, .stdio_count = 3, .stdio = stdio };
    int                  r = uv_spawn(loop, &process, &o);
    if (r != 0) {
        at_die("cannot start %s: %s", command[0], uv_strerror(r));
    }
    started = running = 1;
}

/* ---- session ---- */

/**
 * Called after every connect: asks for the state of the cluster.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf b = { 0 }, empty = { 0 };
    at_log("connected to the master");
    at_keeper_ready();
    if (!started) {
        start_program();
    }

    at_line_start(&b, id, cluster);
    tell_program(b);
    at_client_send(c, AT_MSG_WATCH, 0, &empty);
}

/**
 * Passes on what the master says about the cluster to the program.
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       nonzero if the message is valid
 */
static int pass_on(const at_frame *f, at_arena *arena) {
    at_buf b = { 0 };
    if (f->type == AT_MSG_RECOVERY) {
        at_recovery_state recovery;
        if (at_decode_recovery_state(arena, f->data, f->len, &recovery) != AT_OK) {
            return 0;
        }
        at_line_recovery(&b, &recovery);
        tell_program(b);
        return 1;
    }

    if (f->type == AT_MSG_NODE) {
        at_node_info node;
        if (at_decode_node_info(arena, f->data, f->len, &node) != AT_OK) {
            return 0;
        }
        at_line_node(&b, &node);
        tell_program(b);
        return 1;
    }

    if (f->type == AT_MSG_TASK) {
        at_task_info task;
        if (at_decode_task_info(arena, f->data, f->len, &task) != AT_OK) {
            return 0;
        }
        at_line_task(&b, &task);
        tell_program(b);
        return 1;
    }

    /* The program need not know of the other messages. */
    return 1;
}

/**
 * Passes on a text: the manager's document or secret, or the output of a task.
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       nonzero if the message is valid
 */
static int pass_on_text(const at_frame *f, at_arena *arena) {
    at_buf       b = { 0 };
    at_document  text;
    at_log_lines log;
    if (f->type == AT_MSG_LOG) {
        if (at_decode_log_lines(arena, f->data, f->len, &log) != AT_OK) {
            return 0;
        }
        tell_log(log.ok, log.data, log.len);
        return 1;
    }

    if (at_decode_document(arena, f->data, f->len, &text) != AT_OK) {
        return 0;
    }
    at_line_text(&b, f->type == AT_MSG_SECRET ? "secret" : "document", text.data, text.len);
    tell_program(b);
    return 1;
}

/**
 * Called when the program has been told everything.
 */
static void on_synced(void) {
    at_buf b = { 0 };
    at_line_ready(&b);
    tell_program(b);
    synced        = 1;
    reading_since = uv_now(at_net_loop(net));
    resend_claims();
    handle_lines();
    listen_to_program();
}

/**
 * Handles the answer to a claim.
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       nonzero if the message is valid
 */
static int got_claim_result(const at_frame *f, at_arena *arena) {
    at_claim_result result;
    if (at_decode_claim_result(arena, f->data, f->len, &result) != AT_OK) {
        return 0;
    }
    on_result(&result);
    return 1;
}

/**
 * Handles a message from the master.
 * @param c    the session with the master
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    if (at_updater_message(net, c, f) == AT_UPDATER_RESTART) {
        stop(0);
        return;
    }

    at_arena arena = { 0 };
    int      ok    = 1;

    if (f->type == AT_MSG_SYNCED) {
        on_synced();
    } else if (f->type == AT_MSG_CLAIM_RESULT) {
        ok = got_claim_result(f, &arena);
    } else if (f->type == AT_MSG_DOCUMENT || f->type == AT_MSG_SECRET || f->type == AT_MSG_LOG) {
        ok = pass_on_text(f, &arena);
    } else {
        ok = pass_on(f, &arena);
    }

    if (!ok) {
        at_die("bad message from the master");
    }
    at_arena_free(&arena);
}

/**
 * Called when the connection to the master is lost.
 * @param c       the session with the master
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    static const char why[] = "the connection was lost";
    (void)c;
    (void)ctx;
    at_manager_lost(reason);
    synced = 0;
    listen_to_program();
    tell_log(0, why, sizeof why - 1);
}

/**
 * Called when the master refuses this manager for good.
 * @param c        the session with the master
 * @param code     why, an at_reject_code
 * @param message  the same in words
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    at_log("the master refused: %s", message);
    stop(1);
}

/**
 * Looks every second whether we are done.
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    if (at_client_waiting(client)) {
        at_keeper_ready(); /* as good as connected */
        if (started) {
            at_log("another instance has taken over");
            stop(1);
        }
    }

    /* After its end, what it asked last is still carried out. */
    int silent = all_read || uv_now(timer->loop) - reading_since > READ_MS;
    if (started && !running && synced && silent && !nclaims) {
        stop(exit_status);
    }
}

/**
 * Stops the manager.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    stop(0);
}

/* ---- starting up ---- */

#define HELP "atlas manager --help"

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas manager NAME [options] -- PROGRAM [ARGUMENT]...\n"
           "       atlas manager --create-config NAME\n"
           "                     [-- PROGRAM [ARGUMENT]...]\n"
           "       atlas manager FOLDER\n"
           "       atlas manager supervisor ...   the one for services, that comes with Atlas\n");

    printf("The first starts a manager of your own: a program, in any language, that decides what\n"
           "runs. It is told what is in the cluster, and asks for things, in lines of JSON: see\n"
           "docs/managers.md. The second makes a folder with a certificate and settings, to copy to\n"
           "a server; the third starts what is in there.\n"
           "\n");

    printf("  --master ADDR     may be repeated; default 127.0.0.1:7400\n"
           "  --tls DIR         certificates; default $ATLAS_TLS\n"
           "  --id ID           tells managers apart; default NAME. One that starts with an ID that\n"
           "                    is in use takes over from the other\n"
           "  --standby         instead, wait until the other is gone\n");
    exit(0);
}

/**
 * Reads an option that has a value. Exits if it is not valid.
 * @param name     the option
 * @param value    its value, or NULL
 * @param masters  where to add the address of a master
 * @param o        the client's options
 */
static void read_option(const char *name, char *value, const char **masters, at_client_options *o) {
    static const char *const known[] = { "--master", "--tls", "--id", NULL };
    if (value && strcmp(name, "--master") == 0) {
        masters[o->nmasters++] = value;
        return;
    }
    if (value && strcmp(name, "--tls") == 0) {
        tls_dir = value;
        return;
    }

    if (value && strcmp(name, "--id") == 0) {
        id = value;
        return;
    }
    if (value && strcmp(name, "--program") == 0) { /* from the settings */
        static int n;
        command[n++] = value;
        return;
    }

    at_bad_option(HELP, known, name, value);
}

/**
 * Reads the arguments. Exits if they are not valid.
 * @param argc     number of arguments
 * @param argv     the arguments, with NULL at the end
 * @param masters  set to the masters' addresses; has room for argc of them
 * @param o        set to the client's options
 */
static void parse_args(int argc, char **argv, const char **masters, at_client_options *o) {
    for (int i = folder ? 1 : 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { /* this counts, and not the settings */
            runs_in = NULL;
            memcpy(command, argv + i + 1, (size_t)(argc - i) * sizeof *command);
            break;
        }

        if (strcmp(argv[i], "--standby") == 0) {
            o->standby = 1;
            continue;
        }
        read_option(argv[i], argv[i + 1], masters, o);
        i++;
    }

    if (!id || !command[0]) {
        at_misuse(HELP, "which program is it? Put it at the end, such as: atlas manager %s -- python batch.py", folder ? folder : argv[1]);
    }
    at_manager_options(HELP, o, masters, id);
}

/**
 * Closes a handle, unless it is closed already.
 * @param h  the handle
 */
static void close_handle(void *h) {
    if (!uv_is_closing(h)) {
        uv_close(h, NULL);
    }
}

/**
 * Connects to the master, and runs until the program ends or is to stop.
 * @param o  the client's options
 */
static void run(const at_client_options *o) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };
    net                                      = at_open_net(tls_dir);
    cluster                                  = at_net_cluster(net);
    client                                   = at_manager_connect(net, o, &handlers);
    at_manager_loop(net, on_tick, on_signal);

    at_log("stopping; what it started keeps running");
    if (started) {
        close_handle(&to_program);
        close_handle(&from_program);
        close_handle(&stop_timer);
    }
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
}

/**
 * Runs a manager of one's own.
 * @param argc  number of arguments
 * @param argv  a name, and the arguments, with NULL at the end; without a
 *              folder, the manager's name comes first
 * @param from  the folder that its settings are from, or NULL
 * @return      the exit status
 */
int at_manager_main(int argc, char **argv, const char *from) {
    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        usage();
    }

    const char      **masters = at_xcalloc((size_t)argc + 1, sizeof *masters);
    at_client_options o       = { 0 };
    command                   = at_xcalloc((size_t)argc + 1, sizeof *command);
    folder = runs_in = from;
    id               = folder ? NULL : argv[1];
    parse_args(argc, argv, masters, &o);
    run(&o);

    while (nclaims) {
        forget_claim(nclaims - 1);
    }
    free(claims);
    at_buf_free(&input);
    free(command);
    free(masters);
    return at_install_status(exit_status);
}
