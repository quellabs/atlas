#include "manager/common.h"

#include "cli/config.h"
#include "core/util.h"

#include <signal.h>
#include <string.h>

#define TICK_MS 1000

static at_net *connected; /* the network of the session */
static int     refused;

/**
 * Reads an option that every manager has.
 *
 * @param name     the option
 * @param value    its value, or NULL if it is the last word
 * @param masters  the masters' addresses, to which one is added
 * @param o        the client's options
 * @param id       set to the ID
 * @param tls_dir  set to where the certificates are
 * @return         nonzero if it is one of those
 */
int at_manager_option(const char *name, const char *value, const char **masters, at_client_options *o, const char **id, const char **tls_dir) {
    if (!value) {
        return 0;
    }
    if (strcmp(name, "--master") == 0) {
        masters[o->nmasters++] = value;
    } else if (strcmp(name, "--cluster") == 0) {
        o->cluster = value;
    } else if (strcmp(name, "--tls") == 0) {
        *tls_dir = value;
    } else if (strcmp(name, "--id") == 0) {
        *id = value;
    } else {
        return 0;
    }
    return 1;
}

/**
 * Completes the options of a manager. Exits if the ID is not one for managers.
 *
 * @param help     the command that explains how it is used
 * @param o        the options, with the number of masters and the cluster
 * @param masters  their addresses; has room for one
 * @param id       the manager's ID
 */
void at_manager_options(const char *help, at_client_options *o, const char **masters, const char *id) {
    /* Tasks that were run by hand are not a manager's. */
    if (strcmp(id, AT_ADMIN_OWNER) == 0) {
        at_misuse(help, "the ID %s is for tasks that people run", id);
    }

    if (!o->nmasters) {
        masters[o->nmasters++] = "127.0.0.1:7400";
    }
    o->masters        = masters;
    o->id             = id;
    o->role           = AT_ROLE_MANAGER;
    o->max_backoff_ms = 5000;
    o->instance_file  = at_config_instance_file("manager");
}

/**
 * Connects to the master. Exits if the options are not valid.
 *
 * @param net       the network
 * @param o         the options
 * @param handlers  what to call
 * @return          the session
 */
at_client *at_manager_connect(at_net *net, const at_client_options *o, const at_client_handlers *handlers) {
    at_client *client = at_client_start(net, o, handlers, NULL);
    if (!client) {
        at_die("a master's address, the cluster's name or the ID is not valid; or a master is on another machine, which takes --tls");
    }
    connected = net;
    return client;
}

/**
 * Called when the master refuses this manager for good: stops.
 *
 * @param c        not used
 * @param code     not used
 * @param message  why
 * @param ctx      not used
 */
void at_manager_refused(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    at_log("the master refused: %s", message);
    refused = 1;
    at_net_stop(connected);
}

/**
 * Tells how a manager ended.
 *
 * @return  the exit status
 */
int at_manager_status(void) {
    return refused;
}

/**
 * Runs until the network is stopped.
 *
 * @param net        the network
 * @param on_tick    called every second
 * @param on_signal  called when we are asked to stop
 */
void at_manager_loop(at_net *net, uv_timer_cb on_tick, uv_signal_cb on_signal) {
    /* Closing them takes longer than this function. */
    static uv_timer_t  tick;
    static uv_signal_t signals[2];
    uv_loop_t         *loop = at_net_loop(net);
    uv_timer_init(loop, &tick);
    uv_timer_start(&tick, on_tick, TICK_MS, TICK_MS);
    for (int i = 0; i < 2; i++) {
        uv_signal_init(loop, &signals[i]);
        uv_signal_start(&signals[i], on_signal, i ? SIGTERM : SIGINT);
    }
    at_net_run(net);

    uv_close((uv_handle_t *)&tick, NULL);
    uv_close((uv_handle_t *)&signals[0], NULL);
    uv_close((uv_handle_t *)&signals[1], NULL);
}

/**
 * Writes down that the connection to the master is lost.
 *
 * @param reason  why, an at_close_reason
 */
void at_manager_lost(int reason) {
    if (reason != AT_CLOSE_SHUTDOWN) {
        at_log("lost the master (%s); reconnecting", at_close_reason_name(reason));
    }
}
