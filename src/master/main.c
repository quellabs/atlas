/* atlas master: keeps the cluster state and decides on claims.
 *
 * This file only starts the master and stops it. master.c holds what the
 * modules share; peers/ handles who is connected, state/ applies what the
 * masters agree on, members/ is about the masters themselves, recovery/ about
 * a cluster that has lost its masters, and security/ about blocks and logins
 * for registries. */
#include "cli/programs.h"
#include "master/api/api.h"
#include "master/api/processes.h"
#include "core/util.h"
#include "master/master.h"
#include "master/members/members.h"
#include "master/members/version.h"
#include "master/peers/peers.h"
#include "master/peers/workers.h"
#include "master/security/logins.h"
#include "master/state/apply.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/rollout.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

static const char *listen_addr = "127.0.0.1:7400";
static const char *api_listen  = AT_API_LISTEN; /* for managers */
static const char *tls_dir;
static uint64_t    lost_ms = 60000;

/**
 * Called every second.
 * @param timer  the timer
 */
static void on_second(uv_timer_t *timer) {
    int leading = at_master_leading();
    if (leading || at_replica_leader_address(at_master_replica())) {
        at_keeper_ready();
    }
    if (leading) {
        at_workers_find_lost(uv_now(timer->loop), lost_ms);
        at_version_raise(uv_now(timer->loop));
    }
    at_rollout_tick(leading);
    at_processes_tick(leading);
}

/**
 * Stops the master.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    at_master_stop();
}

#define HELP "atlas master --help"

static const char *const option_names[] = { "--name", "--listen", "--address", "--api", "--api-advertise", "--master", "--tls", "--journal", "--lost-after", "--compact", NULL };

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas master [FOLDER] [options]\n"
           "       atlas master --create-config NAME [--new-cluster] [--address ADDR] [--api ADDR] [--api-advertise ADDR]\n"
           "The first starts a master, with the settings in FOLDER. The second makes such a folder\n"
           "of the current cluster (see atlas connect), to copy to a server.\n"
           "\n");

    printf("  --new-cluster       start a new cluster, if there is no journal yet; without this\n"
           "                      it asks the masters to let it join theirs\n"
           "  --master ADDR       where those are; repeatable\n"
           "  --name ID           this master's ID, as in its certificate; default m1\n"
           "  --listen ADDR       default 127.0.0.1:7400\n"
           "  --address ADDR      where others reach it, if that is different\n"
           "  --api ADDR          where it listens for managers; default 127.0.0.1:7401\n"
           "  --api-advertise ADDR  where managers reach it, if that is different\n");

    printf("  --tls DIR           certificates; default $ATLAS_TLS\n"
           "  --journal FILE      default atlas.journal\n"
           "  --lost-after SECS   declare a disconnected node lost; default 60\n");
    exit(0);
}

/**
 * Handles an option that has a value.
 * @param name   the option
 * @param value  its value
 * @return       nonzero if it is valid
 */
static int set_option(const char *name, const char *value) {
    at_replica_options *options = at_master_options();

    /* Who we are, and where. */
    if (strcmp(name, "--name") == 0 && at_id_valid(value)) {
        options->id = value;
        return 1;
    }
    if (strcmp(name, "--listen") == 0 && strlen(value) <= AT_ADDR_MAX) {
        listen_addr = value;
        return 1;
    }

    if (strcmp(name, "--address") == 0 && strlen(value) <= AT_ADDR_MAX) {
        options->address = options->join_address = value;
        return 1;
    }

    /* Where managers reach us. */
    if (strcmp(name, "--api") == 0 && strlen(value) <= AT_ADDR_MAX) {
        api_listen = value;
        return 1;
    }
    if (strcmp(name, "--api-advertise") == 0 && strlen(value) <= AT_ADDR_MAX) {
        options->api = value;
        return 1;
    }

    if (strcmp(name, "--master") == 0 && at_addr_valid(value)) {
        return at_members_add_address(value);
    }

    /* Where we keep things. */
    if (strcmp(name, "--tls") == 0) {
        tls_dir = value;
        return 1;
    }
    if (strcmp(name, "--journal") == 0) {
        options->path = value;
        return 1;
    }

    /* How we behave. */
    if (strcmp(name, "--lost-after") == 0 && atoi(value) > 0) {
        lost_ms = (uint64_t)atoi(value) * 1000;
        return 1;
    }
    if (strcmp(name, "--compact") == 0 && at_parse_memory(value)) {
        options->compact_size = (size_t)at_parse_memory(value);
        return 1;
    }
    return 0;
}

/**
 * Reads the arguments.
 * @param argc  number of arguments
 * @param argv  the arguments
 */
static void parse_args(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            usage();
        }

        if (strcmp(argv[i], "--new-cluster") == 0) {
            at_master_options()->new_cluster = 1;
            continue;
        }
        if (i + 1 < argc && set_option(argv[i], argv[i + 1])) {
            i++;
            continue;
        }
        at_bad_option(HELP, option_names, argv[i], argv[i + 1]);
    }
}

/**
 * Checks the addresses for managers. Every master's record says where they
 * reach it, so it has to be one that they can.
 */
static void check_api(void) {
    const at_net       *net     = at_master_net();
    at_replica_options *options = at_master_options();
    if (!at_addr_allowed(net, api_listen)) {
        at_die("cannot listen for managers on %s: it is not valid, or it is not on this machine only, which takes --tls", api_listen);
    }

    /* What it advertises has to go with where it listens. */
    const char *why = at_addr_advertised(api_listen, options->api);
    if (why) {
        at_die("managers could not reach this master (--api %s, --api-advertise %s): %s", api_listen, options->api ? options->api : "not given", why);
    }
    if (!options->api) {
        options->api = api_listen;
    }
    if (!at_addr_allowed(net, options->api)) {
        at_die("%s is not a valid address", options->api);
    }
}

/**
 * Checks the addresses.
 */
static void check_addresses(void) {
    const at_net       *net     = at_master_net();
    at_replica_options *options = at_master_options();
    if (!at_addr_allowed(net, listen_addr)) {
        at_die("cannot listen on %s: it is not valid, or it is not on this machine only, which takes --tls", listen_addr);
    }

    /* Others reach us where we listen, unless we are told otherwise. */
    if (!options->address) {
        options->address = listen_addr;
    }
    options->port = (uint16_t)atoi(strrchr(listen_addr, ':') + 1);
    if (!at_addr_allowed(net, options->address)) {
        at_die("%s is not a valid address", options->address);
    }

    /* Everyone would be sent to their own machine. */
    if (options->new_cluster && at_addr_anywhere(options->address)) {
        at_die("with --new-cluster and --listen %s, give the address where others can reach this master: --address ADDR", listen_addr);
    }
    check_api();
}

/**
 * Runs until told to stop.
 */
static void run(void) {
    uv_loop_t *loop = at_net_loop(at_master_net());

    /* Closing them ends after this has returned. */
    static uv_timer_t  seconds;
    static uv_signal_t sigint, sigterm;
    uv_timer_init(loop, &seconds);
    uv_timer_start(&seconds, on_second, 1000, 1000);

    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    at_log("master %s of cluster %s listening on %s", at_master_options()->id, at_net_cluster(at_master_net()), listen_addr);
    at_net_run(at_master_net());
    at_log("stopping");
    at_api_stop();

    uv_close((uv_handle_t *)&seconds, NULL);
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);
}

/**
 * Starts listening, and then the replica. Listening comes first: it keeps a
 * second master off the same journal. No connection is handled until the loop
 * runs.
 */
static void start(void) {
    static const at_server_handlers  handlers = { at_peers_hello, at_peers_message, at_peers_closed };
    static const at_replica_handlers changes  = { at_apply_commit, at_apply_check, at_apply_save, at_apply_restore, at_members_lead, at_members_committed, at_members_send, at_members_other, at_version_get, at_peers_is_blocked };
    at_server                       *server   = at_server_start(at_master_net(), listen_addr, &handlers, NULL);
    if (!server) {
        at_die("cannot listen on %s", listen_addr);
    }
    at_master_set_server(server);
    if (!at_api_start(api_listen)) {
        at_die("cannot listen for managers on %s", api_listen);
    }

    at_members_load();
    at_master_set_replica(at_replica_start(at_master_net(), at_master_options(), &changes, NULL));
    at_members_tell();
    at_version_start();
}

/**
 * Runs the master.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_master_main(int argc, char **argv) {
    parse_args(argc, argv);
    at_master_open(tls_dir);
    at_peers_start();
    check_addresses();
    at_master_new_cluster();
    at_logins_start(at_master_options()->path);
    start();
    run();

    /* The replica stops before the network that it uses is gone. */
    at_rollout_stop();
    at_replica_stop(at_master_replica());
    at_master_close();
    at_members_free();
    at_logins_stop();
    return at_install_status(0);
}
