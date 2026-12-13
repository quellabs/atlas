/* atlas manager supervisor: keeps services running. It is told what should run, by a
 * file or through the cluster, compares that with what does run, and starts and stops tasks to match. */
#include "atlas/session.h"
#include "atlas/state.h"
#include "cli/programs.h"
#include "core/util.h"
#include "manager/common.h"
#include "services/plan.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/updater.h"
#include "web/web.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define ENDED_MAX 5 /* tasks of a service that have ended, for the web page */

static at_net     *net;
static at_client  *client;
static const char *id = "services";
static const char *tls_dir;

static at_view           view;
static at_view           whole;  /* the same with everything, for the web page */
static int               synced; /* the view is complete */
static at_services       services;
static at_service_state *states; /* one for each of the services */

static const char *path; /* of the file; NULL if what was deployed to the cluster counts */
static char       *text; /* the description of the services as last seen, valid or not */
static size_t      text_len;
static int         described; /* we have had a valid one */
static int         standby;
static const char *web_addr; /* where the web page is, or NULL for the default */
static int         no_web;

/* The claim we are waiting for. One at a time: the next one can then see what
 * the last one took. */
static struct {
    uint64_t seq; /* 0 if there is none */
    char     service[AT_ID_MAX + 1];
    char     node[AT_ID_MAX + 1];
} claimed;

static int recovering; /* claims are refused until the master says that the recovery is done */

/**
 * Returns the time.
 * @return  milliseconds since some moment
 */
static uint64_t now_ms(void) {
    return uv_now(at_net_loop(net));
}

/* ---- what should run ---- */

/**
 * Replaces the services by those just read. What we remember about a service
 * is kept, if its description has not changed.
 * @param fresh  the new services
 */
static void replace_services(const at_services *fresh) {
    at_service_state *fresh_states = at_xcalloc(fresh->n + 1, sizeof *fresh_states);
    for (size_t i = 0; i < services.n; i++) {
        const at_service *s = at_services_find(fresh, services.items[i].task.group);
        if (s && strcmp(s->hash, services.items[i].hash) == 0) {
            fresh_states[s - fresh->items] = states[i];
        } else {
            free(states[i].avoid);
        }
    }

    free(states);
    at_services_free(&services);
    states   = fresh_states;
    services = *fresh;
}

/**
 * Uses a description of the services, if it is another one than the last. If it
 * is not valid, the services stay as they were.
 * @param fresh_text  the description, which is freed later
 * @param len         its length
 * @param from        where it comes from, for the log
 * @return            nonzero, unless it is not valid
 */
static int use_text(char *fresh_text, size_t len, const char *from) {
    if (text && len == text_len && memcmp(fresh_text, text, len) == 0) {
        free(fresh_text);
        return 1;
    }
    free(text);
    text     = fresh_text;
    text_len = len;

    at_services fresh;
    char        error[256];
    if (!at_services_parse(&fresh, text, len, error, sizeof error)) {
        at_log("%s: %s", from, error);
        return 0;
    }

    replace_services(&fresh);
    described = 1;
    at_log("%s: %zu services", from, services.n);
    return 1;
}

/**
 * Looks at the file, if there is one.
 * @return  nonzero, unless it cannot be read or is not valid
 */
static int load(void) {
    size_t len;
    if (!path) {
        return 1;
    }
    char *fresh = at_read_file(path, AT_MAX_DOCUMENT, &len);
    return fresh && use_text(fresh, len, path);
}

/**
 * Handles the description of the services that was deployed to the cluster, or
 * the password of the web page, which is our secret.
 * @param f  the master's message
 */
static void got_document(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    if (at_decode_document(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    if (f->type == AT_MSG_SECRET) {
        at_web_password(&m);
    } else if (!path) { /* otherwise the file counts */
        char *fresh = at_xcalloc(1, m.len + 1);
        memcpy(fresh, m.data, m.len);
        use_text(fresh, m.len, "deployed");
        at_web_saved();
    }
    at_arena_free(&arena);
}

/* ---- starting and stopping ---- */

/**
 * Asks the master to stop a task.
 * @param t    the task
 * @param why  the reason, for the log
 */
static void stop(at_view_task *t, const char *why) {
    const at_task_ref *ref = &t->info.status.task;
    at_buf             b   = { 0 };
    at_log("stopping %s on %s: %s", ref->id, t->info.node, why);
    if (at_encode_task_ref(&b, ref) == AT_OK) {
        at_client_send(client, AT_MSG_TASK_STOP, 0, &b);
    }
    at_buf_free(&b);
    t->stopping = 1;
}

/**
 * Claims resources for another copy of a service.
 * @param s     the service
 * @param node  where to run it
 */
static void claim_copy(const at_service *s, const char *node) {
    char     task_id[AT_ID_MAX + 1];
    unsigned copy = (unsigned)(at_random64() & 0xffffffffu);
    snprintf(task_id, sizeof task_id, "%s.%s.%08x", s->task.group, s->hash, copy);
    snprintf(claimed.service, sizeof claimed.service, "%s", s->task.group);
    snprintf(claimed.node, sizeof claimed.node, "%s", node);
    claimed.seq = at_random64() | 1;

    /* With ports, a second copy on the node could not start. */
    at_placement p = { node, s->task };
    at_condition k = { AT_IF_GROUP_ABSENT, node, s->task.group };
    at_claim     m = { claimed.seq, &p, &k, 1, s->task.nports > 0 };
    at_buf       b = { 0 };
    p.task.id      = task_id;
    if (at_encode_claim(&b, &m) != AT_OK) {
        at_die("cannot encode a claim for %s", s->task.group);
    }

    at_log("starting %s on %s", task_id, node);
    at_client_send(client, AT_MSG_CLAIM, claimed.seq, &b);
    at_buf_free(&b);
}

/**
 * Starts another copy of a service, unless that has to wait.
 * @param s      the service
 * @param state  what we remember about it
 */
static void start_copy(const at_service *s, at_service_state *state) {
    uint64_t now = now_ms();
    if (claimed.seq || recovering || now < state->next_start) {
        return;
    }
    if (now >= state->avoid_until) {
        state->navoid = 0;
    }

    const char *node = at_plan_node(&view, id, s, state);
    if (node) {
        state->waiting = 0;
        claim_copy(s, node);
        return;
    }

    /* Say why it waits once, not every time we look. */
    if (state->waiting) {
        return;
    }
    char why[256];
    state->waiting = 1;
    at_plan_why_waiting(&view, s, why, sizeof why);
    at_log("%s is %s", s->task.group, why);
}

/**
 * Tells the master that we know how one of our tasks has ended, so that it may
 * forget that.
 * @param ref  the task
 */
static void say_seen(const at_task_ref *ref) {
    at_buf b = { 0 };
    if (at_encode_task_ref(&b, ref) == AT_OK) {
        at_client_send(client, AT_MSG_TASK_SEEN, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Forgets the copies that held their place after being lost, once that is
 * over: their node is back or removed, or their service changed.
 */
static void release_held(void) {
    size_t i = 0;
    while (i < view.ntasks) {
        at_view_task *t = view.tasks[i];
        if (at_task_final(t->info.status.state) && !at_plan_holds(&view, t, at_services_find(&services, t->info.group))) {
            say_seen(&t->info.status.task);
            at_view_remove_task(&view, t);
        } else {
            i++;
        }
    }
}

/**
 * Brings what runs closer to what should run.
 */
static void reconcile(void) {
    if (!synced || !described) {
        return;
    }
    release_held();

    for (size_t i = 0; i < view.ntasks; i++) {
        at_view_task *t = view.tasks[i];
        if (!t->stopping && !at_services_find(&services, t->info.group)) {
            stop(t, "its service was removed");
        }
    }

    for (size_t i = 0; i < services.n; i++) {
        const at_service *s    = &services.items[i];
        at_plan           plan = at_plan_service(&view, id, s, now_ms());

        /* Each copy that is stopped changes the plan. */
        while (plan.stop) {
            stop(plan.stop, at_plan_is_current(plan.stop, s) ? "there are too many copies" : "it is out of date");
            plan = at_plan_service(&view, id, s, now_ms());
        }

        /* A copy that fails its health check is stopped only if no copy is
         * missing, or if the missing one has no place anyway. */
        if (plan.sick && (!plan.start || states[i].waiting)) {
            at_plan_ended(&states[i], plan.sick, now_ms());
            stop(plan.sick, "it fails its health check");
        }
        if (plan.start) {
            start_copy(s, &states[i]);
        }
    }
}

/**
 * Replaces all copies of a service, one after the other, as if its description
 * had changed.
 * @param service  its name
 */
static void restart(const char *service) {
    for (size_t i = 0; i < view.ntasks; i++) {
        at_view_task *t = view.tasks[i];
        if (strcmp(t->info.group, service) != 0) {
            continue;
        }

        /* The web page shows it too. */
        at_view_task *same = at_view_find_task(&whole, id, t->info.status.task.id);
        t->outdated        = 1;
        if (same) {
            same->outdated = 1;
        }
    }
}

/**
 * Returns the description of the services.
 * @param len  set to its length
 * @return     the description, or NULL
 */
static const char *description(size_t *len) {
    *len = text_len;
    return text;
}

/* ---- what the master told us ---- */

/**
 * Remembers a task for the web page. Of those that have ended, only the last
 * ones of each group.
 * @param f  the master's message
 */
static void got_any_task(const at_frame *f) {
    const at_view_task *t = at_view_got_task(&whole, f);

    /* Count the tasks of its group and owner that have ended, and find the
     * first of them. */
    at_view_task *first = NULL;
    size_t        n     = 0;
    for (size_t i = 0; t && i < whole.ntasks; i++) {
        at_view_task *o = whole.tasks[i];
        if (at_task_final(o->info.status.state) && strcmp(o->info.group, t->info.group) == 0 && strcmp(o->info.status.task.owner, t->info.status.task.owner) == 0) {
            first = first ? first : o;
            n++;
        }
    }

    if (n > ENDED_MAX) {
        at_view_remove_task(&whole, first);
    }
}

/**
 * Handles the end of one of our tasks.
 * @param t  the task
 */
static void on_ended(const at_view_task *t) {
    const at_task_status *status = &t->info.status;
    at_log("%s on %s: %s%s%s", status->task.id, t->info.node, at_task_state_name(status->state), *status->message ? ", " : "", status->message);

    /* One of an older description says nothing about the current one. */
    const at_service *s = at_services_find(&services, t->info.group);
    if (s && !t->stopping && at_plan_is_current(t, s)) {
        at_plan_ended(&states[s - services.items], t, now_ms());
    }
}

/**
 * Handles what the master says about a task. We remember only tasks that are
 * ours and have not ended, and those lost with a node that may still run them,
 * of a service that must not overlap: see at_plan_holds.
 * @param f  the message
 */
static void got_task(const at_frame *f) {
    size_t        before = view.ntasks;
    at_view_task *t      = at_view_got_task(&view, f);
    if (!t) {
        at_die("bad message from the master");
    }

    int is_new = view.ntasks > before;
    int ended  = at_task_final(t->info.status.state);
    int ours   = strcmp(t->info.status.task.owner, id) == 0;
    if (ours && ended && !is_new) {
        on_ended(t);
    }

    /* Not forgetting it keeps it with the master too, for when we restart. */
    if (ours && at_plan_holds(&view, t, at_services_find(&services, t->info.group))) {
        return;
    }
    if (ours && ended) {
        say_seen(&t->info.status.task);
    }

    if (!ours || ended) {
        at_view_remove_task(&view, t);
    } else if (t->info.status.state == AT_TASK_RUNNING && !t->running_since) {
        t->running_since = now_ms();
    }
}

/**
 * Handles the answer to our claim. If it was accepted, the task has been
 * announced already.
 * @param r  the answer
 */
static void on_result(const at_claim_result *r) {
    if (!claimed.seq || r->seq != claimed.seq) {
        return;
    }
    claimed.seq = 0;

    /* A newer instance with our ID has taken over. */
    if (r->code == AT_CLAIM_FENCED) {
        if (standby) {
            return; /* we are about to be disconnected, and will wait */
        }
        at_die("a newer instance has taken over");
    }
    if (r->code == AT_CLAIM_ACCEPTED) {
        return;
    }

    /* The master tells when the recovery is done; until then every node
     * refuses. */
    if (r->code == AT_CLAIM_RECOVERING) {
        recovering = 1;
        return;
    }

    /* Try other nodes first; this one may have a place later. */
    at_log("no place for %s on %s: %s", claimed.service, claimed.node, r->message);
    const at_service *s = at_services_find(&services, claimed.service);
    if (s) {
        at_service_state *state = &states[s - services.items];
        state->avoid            = at_xrealloc(state->avoid, (state->navoid + 1) * sizeof *state->avoid);
        snprintf(state->avoid[state->navoid++], sizeof *state->avoid, "%s", claimed.node);
        state->avoid_until = now_ms() + AT_AVOID_MS;
    }
}

/**
 * Takes the master's word on whether the cluster is being recovered.
 * @param f  the message
 */
static void got_recovery(const at_frame *f) {
    at_arena          arena = { 0 };
    at_recovery_state m;
    if (at_decode_recovery_state(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    /* Log only a change. */
    if (m.recovering && !recovering) {
        at_log("claims wait until the cluster is recovered");
    } else if (!m.recovering && recovering) {
        at_log("the cluster is recovered: claims are accepted again");
    }
    recovering = m.recovering;
    at_arena_free(&arena);
}

/**
 * Handles the answer to our claim.
 * @param f  the message
 */
static void got_claim_result(const at_frame *f) {
    at_arena        arena = { 0 };
    at_claim_result result;
    if (at_decode_claim_result(&arena, f->data, f->len, &result) != AT_OK) {
        at_die("bad message from the master");
    }
    on_result(&result);
    at_arena_free(&arena);
}

/**
 * Takes note of a node, for the supervisor and for the web page.
 * @param f  the message
 */
static void got_node(const at_frame *f) {
    if (!at_view_got_node(&view, f) || !at_view_got_node(&whole, f)) {
        at_die("bad message from the master");
    }
}

/**
 * Handles the master's word that we know the whole cluster now.
 */
static void got_synced(void) {
    synced = 1;
    if (!described) {
        at_log("no services have been deployed yet: atlas deploy FILE");
    }
}

/* ---- session ---- */

/**
 * Called after every connect: asks for the state of the cluster.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf empty = { 0 };
    at_log("connected to the master");
    at_keeper_ready();
    at_view_clear(&view);
    at_view_clear(&whole);
    recovering = 0; /* a cluster that is being recovered says so first */
    at_client_send(c, AT_MSG_WATCH, 0, &empty);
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
        at_net_stop(net);
        return;
    }

    switch (f->type) {
    case AT_MSG_NODE:
        got_node(f);
        break;
    case AT_MSG_TASK:
        got_any_task(f);
        got_task(f);
        break;

    case AT_MSG_LOG:
        at_web_log(f);
        break;
    case AT_MSG_SYNCED:
        got_synced();
        break;

    case AT_MSG_DOCUMENT:
    case AT_MSG_SECRET:
        got_document(f);
        break;
    case AT_MSG_RECOVERY:
        got_recovery(f);
        break;

    case AT_MSG_CLAIM_RESULT:
        got_claim_result(f);
        break;
    }

    /* Whatever changed may call for starting or stopping copies. */
    reconcile();
}

/**
 * Called when the connection to the master is lost. Whether a claim got
 * through will show after reconnecting.
 * @param c       the session with the master
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    synced      = 0;
    claimed.seq = 0;
    at_web_disconnected();
    at_manager_lost(reason);
}

/**
 * Looks at the file and the services, every second.
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    (void)timer;
    if (at_client_waiting(client)) {
        at_keeper_ready(); /* as good as connected */
    }
    load();
    reconcile();
    at_web_tick();
}

/**
 * Stops the supervisor. What it started keeps running.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    at_net_stop(net);
}

/* ---- starting up ---- */

#define HELP "atlas manager supervisor --help"

static const char *const options[] = { "--master", "--tls", "--id", "--services", "--web", NULL };

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas manager supervisor [FOLDER] [options]\n"
           "       atlas manager supervisor --create-config services\n"
           "The first starts a supervisor, with the settings in FOLDER: it keeps the services running\n"
           "that were deployed with atlas deploy. The second makes such a folder, to copy to a server.\n"
           "\n");

    printf("  --master ADDR     may be repeated; default 127.0.0.1:7400\n"
           "  --tls DIR         certificates; default $ATLAS_TLS\n"
           "  --id ID           tells supervisors apart; default services. One that starts with an\n"
           "                    ID that is in use takes over from the other\n"
           "  --standby         instead, wait until the other is gone\n");

    printf("  --services FILE   run the services in FILE, and follow changes to it, instead of\n"
           "                    those that were deployed\n"
           "  --web ADDR        where the web page is; default port 7480, on 127.0.0.1 without\n"
           "                    certificates, and otherwise on all addresses of this machine\n"
           "  --no-web          no web page\n");
    exit(0);
}

/**
 * Reads the arguments.
 * @param argc     number of arguments
 * @param argv     the arguments
 * @param masters  set to the masters' addresses; has room for argc of them
 * @param o        set to the client's options
 */
static void parse_args(int argc, char **argv, const char **masters, at_client_options *o) {
    for (int i = 1; i < argc; i += 2) {
        if (strcmp(argv[i], "--help") == 0) {
            usage();
        }

        /* These take no value, so the next argument is another option. */
        if (strcmp(argv[i], "--standby") == 0) {
            standby = 1;
            i--;
            continue;
        }
        if (strcmp(argv[i], "--no-web") == 0) {
            no_web = 1;
            i--;
            continue;
        }

        if (i + 1 < argc && strcmp(argv[i], "--web") == 0) {
            web_addr = argv[i + 1];
        } else if (i + 1 < argc && strcmp(argv[i], "--services") == 0) {
            path = argv[i + 1];
        } else if (!at_manager_option(argv[i], argv[i + 1], masters, o, &id, &tls_dir)) {
            at_bad_option(HELP, options, argv[i], argv[i + 1]);
        }
    }

    o->standby = standby;
    at_manager_options(HELP, o, masters, id);
}

/**
 * Connects to the master, and runs until told to stop.
 * @param o  the client's options
 */
static void run(const at_client_options *o) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, at_manager_refused };
    net                                      = at_open_net(tls_dir);
    client                                   = at_manager_connect(net, o, &handlers);
    if (!no_web) {
        at_web_start(&(at_web_host){ net, client, at_net_cluster(net), id, web_addr, tls_dir, path != NULL, &whole, &services, &synced, description, restart });
    }

    at_manager_loop(net, on_tick, on_signal);

    at_log("stopping; the services keep running");
    at_web_stop();
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
}

/**
 * Runs the supervisor.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_supervisor_main(int argc, char **argv) {
    const char      **masters = at_xcalloc((size_t)argc + 1, sizeof *masters);
    at_client_options o       = { 0 };
    parse_args(argc, argv, masters, &o);
    if (!load()) {
        at_die("cannot read the services from %s", path);
    }
    run(&o);

    at_view_clear(&view);
    at_view_clear(&whole);

    for (size_t i = 0; i < services.n; i++) {
        free(states[i].avoid);
    }
    free(states);
    at_services_free(&services);
    free(text);
    free(masters);
    return at_install_status(at_manager_status());
}
