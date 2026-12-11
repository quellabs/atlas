/* atlas manager names: lets containers find services by name. It is a manager
 * that only watches the cluster, and answers questions of DNS about it. */
#include "atlas/session.h"
#include "cli/programs.h"
#include "core/util.h"
#include "manager/common.h"
#include "names/access.h"
#include "names/names.h"
#include "names/server.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/updater.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define HELP          "atlas manager names --help"
#define ADDRESSES_MAX 25
#define REFRESH       10 /* seconds */

static at_net     *net;
static at_client  *client;
static const char *id = "names", *tls_dir, *listen_on;
static at_dns_host server;
static uint32_t    ttl   = 5;
static uint64_t    stale = 3600; /* seconds; 0 = forever */

static at_names names;   /* what we answer with */
static at_names coming;  /* what the master is telling us after a connect, until that is all */
static int      synced;  /* `names` is complete, and is kept up to date */
static int      ever;    /* it has been */
static uint64_t lost_at; /* when it last was */

/* ---- answering ---- */

/**
 * Checks whether what we know can still be relied upon.
 *
 * @return  nonzero if so
 */
static int is_fresh(void) {
    return synced || (ever && (!stale || uv_now(at_net_loop(net)) - lost_at < stale * 1000));
}

/**
 * Tells whether someone may ask us things: the nodes, where containers are, and
 * whoever is on our own network.
 *
 * @param ip  their address
 * @return    nonzero if so
 */
static int allowed(const uint8_t ip[4]) {
    return at_access_local(ip) || at_names_has_node(&names, ip);
}

/**
 * Answers a question.
 *
 * @param out     set to the answer
 * @param packet  the packet with the question
 * @param q       the question
 * @return        the length of the answer, or 0 if it is not about us
 */
static size_t answer(uint8_t out[AT_DNS_ANSWER], const uint8_t *packet, const at_dns_question *q) {
    at_ipv4 ips[ADDRESSES_MAX] = { 0 };
    size_t  room = at_dns_room(q), n = 0;
    if (!at_names_ours(q->name)) {
        return 0;
    }
    if (!is_fresh()) {
        return at_dns_answer(out, packet, q, AT_DNS_FAILED, 0, NULL, 0);
    }
    if (!at_names_known(&names, q->name)) {
        return at_dns_answer(out, packet, q, AT_DNS_UNKNOWN, 0, NULL, 0);
    }

    if (q->type == AT_DNS_A) {
        n = at_names_find(&names, q->name, ips, room < ADDRESSES_MAX ? room : ADDRESSES_MAX);
    }
    return at_dns_answer(out, packet, q, AT_DNS_OK, ttl, ips, n);
}

/* ---- session ---- */

/**
 * Called after every connect: asks for the state of the cluster. Until that is
 * complete, we answer with what we knew.
 *
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_buf empty = { 0 };
    at_log("connected to the master");
    at_keeper_ready();
    at_names_clear(&coming);
    at_client_send(c, AT_MSG_WATCH, 0, &empty);
}

/**
 * Starts using what the master has told us.
 */
static void use(void) {
    at_names_clear(&names);
    names = coming;
    memset(&coming, 0, sizeof coming);
    synced = 1;
    ever   = 1;

    for (size_t i = 0; i < names.view.nnodes; i++) {
        const at_node_info *n = &names.view.nodes[i]->info;
        uint8_t             ip[4];
        if (n->status != AT_NODE_LOST && uv_inet_pton(AF_INET, n->address, ip) != 0) {
            at_log("no IPv4 address is known for %s, so nothing on it has a name: see --address of atlas worker", n->id);
        }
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
    (void)ctx;
    at_names *to = synced ? &names : &coming;
    int       ok = 1;
    if (at_updater_message(net, c, f) == AT_UPDATER_RESTART) {
        at_net_stop(net);
    } else if (f->type == AT_MSG_NODE) {
        ok = at_names_got_node(to, f);
    } else if (f->type == AT_MSG_TASK) {
        ok = at_names_got_task(to, f);
    } else if (f->type == AT_MSG_SYNCED && !synced) {
        use();
    }
    if (!ok) {
        at_die("bad message from the master");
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
    if (synced) {
        lost_at = uv_now(at_net_loop(net));
    }
    synced = 0;
    at_manager_lost(reason);
}

/**
 * Does what has to be done now and then.
 *
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    (void)timer;
    static int ticks, was_fresh;
    if (ticks++ % REFRESH == 0) {
        at_access_refresh();
    }
    if (was_fresh && !is_fresh()) {
        at_log("without a master for too long: names that end in .atlas are not answered any more");
    }
    was_fresh = is_fresh();
}

/**
 * Stops.
 *
 * @param s    not used
 * @param sig  not used
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    at_net_stop(net);
}

/* ---- starting up ---- */

static const char *const options[] = { "--master", "--cluster", "--tls", "--id", "--listen", "--forward", "--ttl", "--stale", NULL };

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas manager names [FOLDER] [options]\n"
           "       atlas manager names --create-config NAME ADDRESS --forward ADDRESS[,ADDRESS]...\n"
           "                     [--ca FOLDER] [--master ADDR]... [--cluster NAME]\n"
           "The first starts a DNS server, with the settings in FOLDER. Containers of workers that\n"
           "have its address as \"dns\" find a service at the name SERVICE.services.atlas. The\n"
           "second makes such a folder, to copy to the server that has this ADDRESS.\n"
           "\n"
           "  --listen IP       where it is asked for names: an address of this machine\n"
           "  --forward IP      the DNS server that knows all other names; may be repeated\n"
           "  --ttl SECS        how long programs may remember an answer; default 5\n"
           "  --stale SECS      how long to go on without a master; default 3600, 0 = forever\n"
           "  --id ID           tells them apart; default names\n"
           "  --master ADDR     may be repeated; default 127.0.0.1:7400\n"
           "  --cluster NAME    default atlas\n"
           "  --tls DIR         certificates; default $ATLAS_TLS\n");
    exit(0);
}

/**
 * Reads an address.
 *
 * @param s    the address, such as 10.0.0.1 or 10.0.0.1:53
 * @param out  set to the address
 */
static void read_address(const char *s, struct sockaddr_in *out) {
    char        ip[64];
    const char *colon = strchr(s, ':');
    size_t      len   = colon ? (size_t)(colon - s) : strlen(s);
    char       *end   = NULL;
    long        port  = colon ? strtol(colon + 1, &end, 10) : 53;
    if (len >= sizeof ip || (end && (*end || end == colon + 1)) || port < 1 || port > 65535) {
        at_misuse(HELP, "\"%s\" is not an IPv4 address", s);
    }
    memcpy(ip, s, len);
    ip[len] = '\0';
    if (uv_ip4_addr(ip, (int)port, out) != 0) {
        at_misuse(HELP, "\"%s\" is not an IPv4 address", s);
    }
}

/**
 * Reads a number of seconds.
 *
 * @param s  the text
 * @return   the number
 */
static uint32_t read_seconds(const char *s) {
    char         *end;
    unsigned long n = strtoul(s, &end, 10);
    if (*s < '0' || *s > '9' || *end || n > 7 * 86400) {
        at_misuse(HELP, "\"%s\" is not a number of seconds, of a week at most", s);
    }
    return (uint32_t)n;
}

/**
 * Reads an option that only we have.
 *
 * @param name   the option
 * @param value  its value
 * @return       nonzero if it is one
 */
static int read_option(const char *name, const char *value) {
    if (strcmp(name, "--listen") == 0) {
        listen_on = value;
        read_address(value, &server.listen);
    } else if (strcmp(name, "--forward") == 0 && server.nforward < AT_DNS_FORWARD_MAX) {
        read_address(value, &server.forward[server.nforward++]);
    } else if (strcmp(name, "--ttl") == 0) {
        ttl = read_seconds(value);
    } else if (strcmp(name, "--stale") == 0) {
        stale = read_seconds(value);
    } else {
        return 0;
    }
    return 1;
}

/**
 * Reads the arguments.
 *
 * @param argc     number of arguments
 * @param argv     the arguments
 * @param masters  set to the masters' addresses; has room for argc of them
 * @param o        set to the client's options
 */
static void parse_args(int argc, char **argv, const char **masters, at_client_options *o) {
    for (int i = 1; i < argc; i += 2) {
        const char *name = argv[i], *value = argv[i + 1];
        if (strcmp(name, "--help") == 0) {
            usage();
        }
        if (value && read_option(name, value)) {
            continue;
        }
        if (!at_manager_option(name, value, masters, o, &id, &tls_dir)) {
            at_bad_option(HELP, options, name, value);
        }
    }

    if (!listen_on || !server.nforward) {
        at_misuse(HELP, "it needs --listen, where it is asked for names, and --forward, for names that are not of the cluster");
    }
    for (size_t i = 0; i < server.nforward; i++) {
        if (memcmp(&server.forward[i].sin_addr, &server.listen.sin_addr, sizeof server.listen.sin_addr) == 0 && server.forward[i].sin_port == server.listen.sin_port) {
            at_misuse(HELP, "--forward is the address of this server itself");
        }
    }
    at_manager_options(HELP, o, masters, id);
}

/**
 * Starts answering. Exits if that is not possible.
 */
static void start_server(void) {
    server.loop    = at_net_loop(net);
    server.allowed = allowed;
    server.answer  = answer;
    at_access_refresh();
    int r = at_dns_start(&server);
    if (r != 0) {
        at_die("cannot be asked for names at %s: %s%s", listen_on, uv_strerror(r), r == UV_EACCES ? "; port 53 takes root, or CAP_NET_BIND_SERVICE" : "");
    }
}

/**
 * Runs the server for names.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_names_main(int argc, char **argv) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, at_manager_refused };
    const char                    **masters  = at_xcalloc((size_t)argc + 1, sizeof *masters);
    at_client_options               o        = { .cluster = "atlas" };
    parse_args(argc, argv, masters, &o);
    net = at_open_net(tls_dir);
    start_server();
    client = at_manager_connect(net, &o, &handlers);

    at_manager_loop(net, on_tick, on_signal);

    at_log("stopping");
    at_dns_stop();
    at_client_stop(client);
    at_net_destroy(net);
    at_client_free(client);
    at_names_clear(&names);
    at_names_clear(&coming);
    free(masters);
    return at_install_status(at_manager_status());
}
