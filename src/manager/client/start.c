#include "manager/client/start.h"

#include "cli/config.h"
#include "core/util.h"
#include "manager/client/upgrades.h"
#include "upgrade/keeper.h"

#include <signal.h>
#include <string.h>

#define TICK_MS 1000

static at_net *connected; /* the network of the connection */
static int     refused;

/**
 * Reads an option that every manager has.
 * @param name     the option
 * @param value    its value, or NULL if it is the last word
 * @param o        the options of the connection
 * @param tls_dir  set to where the certificates are
 * @return         nonzero if it is one of those
 */
int at_start_option(const char *name, const char *value, at_upstream_options *o, const char **tls_dir) {
    if (!value) {
        return 0;
    }

    if (strcmp(name, "--master") == 0) {
        o->master = value;
        return 1;
    }
    if (strcmp(name, "--tls") == 0) {
        *tls_dir = value;
        return 1;
    }

    if (strcmp(name, "--id") == 0) {
        o->id = value;
        return 1;
    }
    return 0;
}

/**
 * Completes the options of a manager. Exits if the ID is not one for managers.
 * @param help  the command that explains how it is used
 * @param o     the options, with the ID
 */
void at_start_options(const char *help, at_upstream_options *o) {
    /* Tasks that were run by hand are not a manager's. */
    if (strcmp(o->id, AT_ADMIN_OWNER) == 0) {
        at_misuse(help, "the ID %s is for tasks that people run", o->id);
    }

    o->master        = o->master ? o->master : AT_API_LISTEN;
    o->identity_file = at_config_instance_file("manager");
}

/**
 * Starts connecting to the masters. Exits if the options are not valid.
 * @param net  the network
 * @param o    the options
 * @param h    what to call
 * @return     the connection
 */
at_upstream *at_start_connect(at_net *net, const at_upstream_options *o, const at_upstream_handlers *h) {
    char         why[512];
    at_upstream *u = at_upstream_start(net, o, h, NULL, why, sizeof why);
    if (!u) {
        at_die("%s", why);
    }
    connected = net;

    /* The process registers to be upgraded, whether it becomes the active
     * instance or stands by. */
    at_upgrades_start(net, o->master, at_upstream_known(u));
    return u;
}

/**
 * Says that the manager does its work: it is subscribed, or stands by while
 * another instance is active. The keeper and the leader hear so.
 */
void at_start_ready(void) {
    at_keeper_ready();
    at_upgrades_ready();
}

/**
 * Called when the masters refuse this manager for good: stops.
 * @param u    not used
 * @param why  why
 * @param ctx  not used
 */
void at_start_fatal(at_upstream *u, const char *why, void *ctx) {
    (void)u;
    (void)ctx;
    at_log("%s", why);
    refused = 1;
    at_net_stop(connected);
}

/**
 * Writes down that the connection to the masters is lost.
 * @param why  what happened
 */
void at_start_lost(const char *why) {
    at_log("%s; reconnecting", why);
}

/**
 * Tells how a manager ended.
 * @return  the exit status
 */
int at_start_status(void) {
    return refused;
}

/**
 * Runs until the network is stopped.
 * @param net        the network
 * @param on_tick    called every second
 * @param on_signal  called when we are asked to stop
 */
void at_start_loop(at_net *net, uv_timer_cb on_tick, uv_signal_cb on_signal) {
    /* Closing them takes longer than this function. */
    static uv_timer_t  tick;
    static uv_signal_t signals[2];
    uv_loop_t         *loop = at_net_loop(net);
    uv_timer_init(loop, &tick);
    uv_timer_start(&tick, on_tick, TICK_MS, TICK_MS);

    /* Ctrl-C and SIGTERM ask us to stop. */
    for (int i = 0; i < 2; i++) {
        uv_signal_init(loop, &signals[i]);
        uv_signal_start(&signals[i], on_signal, i ? SIGTERM : SIGINT);
    }

    at_net_run(net);
    at_upgrades_stop();

    uv_close((uv_handle_t *)&tick, NULL);
    uv_close((uv_handle_t *)&signals[0], NULL);
    uv_close((uv_handle_t *)&signals[1], NULL);
}
