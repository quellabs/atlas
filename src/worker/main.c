/* atlas worker: runs this node's tasks as Docker containers.
 *
 * This file only starts the worker and stops it. worker.c holds what the
 * modules share; startup.c asks Docker about this machine and takes over the
 * containers that a previous run left behind; masters.c is the session with
 * the masters; tasks/ starts, watches and stops the containers; docker/ talks
 * to Docker. */
#include "cli/files.h"
#include "cli/programs.h"
#include "core/util.h"
#include "upgrade/install.h"
#include "worker/startup.h"
#include "worker/tasks/poll.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

/**
 * Stops the worker.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    at_worker_stop();
}

#define HELP "atlas worker --help"

static const char *const options[] = { "--master", "--name", "--tls", "--docker", "--cpu", "--memory", "--volume", "--keep", "--address", "--dns", NULL };

/**
 * Checks whether something is an IP address.
 * @param s  the text
 * @return   nonzero if it is
 */
static int is_ip(const char *s) {
    uint8_t bytes[16];
    return uv_inet_pton(AF_INET, s, bytes) == 0 || uv_inet_pton(AF_INET6, s, bytes) == 0;
}

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas worker [FOLDER] [options]\n"
           "       atlas worker --create-config NAME [--cpu N] [--memory SIZE]\n"
           "The first starts a worker, with the settings in FOLDER. The second makes such a folder\n"
           "of the current cluster (see atlas cluster), to copy to a server; --cpu and --memory\n"
           "limit what it offers, which is otherwise the whole machine.\n");

    printf("\n"
           "  --master ADDR     may be repeated; default 127.0.0.1:7400\n"
           "  --name NODE       default: the host name\n"
           "  --tls DIR         certificates\n"
           "  --docker PATH     Docker's socket or named pipe\n");

    printf("  --cpu N           offer N CPUs; default: all\n"
           "  --memory SIZE     offer this much memory, e.g. 4g; default: all\n"
           "  --volume NAME=PATH  offer a file or directory of this machine, by that\n"
           "                    name; may be repeated\n");

    printf("  --address IP      where other machines reach this one; default: the address that it\n"
           "                    uses to reach the master\n"
           "  --dns IP          the DNS server that containers ask, instead of Docker's\n"
           "                    choice; may be repeated\n");

    printf("  --keep SECS       keep exited containers, and their logs; default 600\n"
           "  --leave           forget which instance of the cluster this worker belongs to, so\n"
           "                    that it can join another; see docs/recovery.md. Then stops\n");
    exit(0);
}

/**
 * Adds a volume that this node offers.
 * @param arg  the volume, as NAME=PATH
 * @return     nonzero if it is valid
 */
static int add_volume(const char *arg) {
    at_worker_settings *s    = at_worker_settings_get();
    const char         *path = strchr(arg, '=');
    if (!path || !path[1] || s->nvolumes == AT_MAX_VOLUMES) {
        return 0;
    }

    size_t len  = (size_t)(path - arg);
    char  *name = at_xcalloc(1, len + 1); /* stays for good */
    memcpy(name, arg, len);
    if (!at_id_valid(name) || at_worker_volume(name)) {
        free(name);
        return 0;
    }

    s->volume_paths[s->nvolumes] = path + 1;
    s->volumes[s->nvolumes++]    = name;
    return 1;
}

/**
 * Reads an option about what this node offers.
 * @param a  the option
 * @param v  its value
 * @return   nonzero if it was one
 */
static int read_offer(const char *a, const char *v) {
    at_worker_settings *s = at_worker_settings_get();
    if (strcmp(a, "--cpu") == 0 && at_parse_cpu(v)) {
        s->total.cpu_milli = at_parse_cpu(v);
        return 1;
    }
    if (strcmp(a, "--memory") == 0 && at_parse_memory(v)) {
        s->total.memory = at_parse_memory(v);
        return 1;
    }

    if (strcmp(a, "--volume") == 0) {
        if (strncmp(v, AT_RESERVED, strlen(AT_RESERVED)) == 0) {
            at_misuse(HELP, "\"%s\" is not a volume of yours: names that start with " AT_RESERVED " are Atlas's own", v);
        }
        if (!add_volume(v)) {
            at_misuse(HELP, "\"%s\" is not a volume: it must be NAME=PATH, with each name once", v);
        }
        return 1;
    }
    return 0;
}

/**
 * Reads an option about names and addresses, or how long containers are kept.
 * @param a  the option
 * @param v  its value
 * @return   nonzero if it was one
 */
static int read_network(const char *a, const char *v) {
    at_worker_settings *s = at_worker_settings_get();
    if (strcmp(a, "--address") == 0 && is_ip(v)) {
        s->address = v;
        return 1;
    }
    if (strcmp(a, "--dns") == 0 && is_ip(v) && s->ndns < AT_DNS_MAX) {
        s->dns[s->ndns++] = v;
        return 1;
    }

    if (strcmp(a, "--keep") == 0) {
        s->keep_ms = strtoull(v, NULL, 10) * 1000;
        return 1;
    }
    return 0;
}

/**
 * Reads an option, and exits if it is not valid.
 * @param a            the option
 * @param v            its value
 * @param docker_path  set by --docker
 * @param tls_dir      set by --tls
 */
static void read_option(const char *a, const char *v, const char **docker_path, const char **tls_dir) {
    at_worker_settings *s = at_worker_settings_get();

    /* The cluster, and this node in it. */
    if (strcmp(a, "--master") == 0 && s->nmasters < sizeof s->masters / sizeof *s->masters) {
        s->masters[s->nmasters++] = v;
        return;
    }
    if (strcmp(a, "--name") == 0 && at_id_valid(v)) {
        snprintf(s->node, sizeof s->node, "%s", v);
        return;
    }

    if (strcmp(a, "--tls") == 0) {
        *tls_dir = v;
        return;
    }
    if (strcmp(a, "--docker") == 0) {
        *docker_path = v;
        return;
    }

    if (!read_offer(a, v) && !read_network(a, v)) {
        at_bad_option(HELP, options, a, v);
    }
}

/**
 * Reads the arguments, and exits if they are not valid.
 * @param argc         number of arguments
 * @param argv         the arguments
 * @param docker_path  set by --docker
 * @param tls_dir      set by --tls
 */
static void parse_args(int argc, char **argv, const char **docker_path, const char **tls_dir) {
    at_worker_settings *s = at_worker_settings_get();
    for (int i = 1; i < argc; i += 2) {
        if (strcmp(argv[i], "--help") == 0) {
            usage();
        }
        if (i + 1 >= argc) {
            at_bad_option(HELP, options, argv[i], NULL);
        }
        read_option(argv[i], argv[i + 1], docker_path, tls_dir);
    }

    if (!s->nmasters) {
        s->masters[s->nmasters++] = "127.0.0.1:7400";
    }
}

/**
 * Offers the certificate for lookups as the volume atlas.lookup, if the
 * worker's folder has one (docs/lookup.md).
 * @param tls_dir  the worker's certificates, or NULL
 */
static void offer_lookup(const char *tls_dir) {
    at_worker_settings *s    = at_worker_settings_get();
    char               *dir  = tls_dir ? at_path_join(tls_dir, "lookup") : NULL;
    char               *path = dir ? at_path_resolve(dir) : NULL; /* stays for good */
    free(dir);
    if (!path || s->nvolumes == AT_MAX_VOLUMES) {
        free(path);
        return;
    }

    s->volume_paths[s->nvolumes] = path;
    s->volumes[s->nvolumes++]    = AT_LOOKUP_VOLUME;
}

/**
 * Runs the worker.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_worker_main(int argc, char **argv) {
    /* The node is named after the machine, unless --name says otherwise. */
    const char *docker_path = NULL, *tls_dir = NULL;
    char        host[256] = "";
    size_t      host_len  = sizeof host;
    uv_os_gethostname(host, &host_len);
    at_worker_copy_id(at_worker_settings_get()->node, host);
    parse_args(argc, argv, &docker_path, &tls_dir);
    offer_lookup(tls_dir);

    at_worker_open(tls_dir, docker_path);
    uv_loop_t  *loop = at_worker_loop();
    uv_signal_t sigint, sigterm;
    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    /* It begins by asking Docker about this machine. */
    at_poll_init();
    at_startup_begin();
    at_net_run(at_worker_net());

    at_log("stopping; containers keep running");
    if (at_worker_client()) {
        at_client_stop(at_worker_client());
    }
    at_docker_close(at_worker_docker());
    at_poll_close();
    at_startup_close();
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);

    at_worker_close();
    at_tasks_remove_all();
    return at_install_status(at_worker_status());
}
