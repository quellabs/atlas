/* atlas worker: runs this node's tasks as containers, with the container
 * system that its "runtime" setting names: for now Docker.
 *
 * This file only starts the worker and stops it. worker.c holds what the
 * modules share; startup.c asks the container system about this machine and
 * takes over the containers that a previous run left behind; masters.c is the
 * session with the masters; tasks/ starts, watches and stops the containers,
 * through runtime.h; docker/ is Docker, as one such system. */
#include "cli/config.h"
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
 * Adds a volume that this node offers. Exits if it is not valid.
 * @param name  its name
 * @param path  the file or directory
 */
static void add_volume(const char *name, const char *path) {
    at_worker_settings *s = at_worker_settings_get();
    if (strncmp(name, AT_RESERVED, strlen(AT_RESERVED)) == 0) {
        at_config_invalid("volumes", "has a name that starts with " AT_RESERVED ": those are Atlas's own");
    }
    if (!at_id_valid(name) || at_worker_volume(name) || !*path || s->nvolumes == AT_MAX_VOLUMES) {
        at_config_invalid("volumes", "has a name that is not an ID or is there twice, an empty path, or too many");
    }

    s->volume_paths[s->nvolumes] = path;
    s->volumes[s->nvolumes++]    = name;
}

/**
 * Reads the attributes that the node's settings give it, such as a rack, for
 * services to choose nodes by. Exits if one is not valid.
 */
static void read_attributes(void) {
    at_worker_settings *s = at_worker_settings_get();
    for (size_t i = 0; i < at_config_count("attributes"); i++) {
        const char *name  = NULL;
        const char *value = at_config_item("attributes", i, &name);
        if (strcmp(name, "node") == 0 || strcmp(name, "os") == 0 || strcmp(name, "arch") == 0) {
            at_config_invalid("attributes", "has node, os or arch: every node has those already");
        }

        /* "name=value", which stays for good. */
        size_t size = strlen(name) + strlen(value) + 2;
        char  *pair = at_xcalloc(1, size);
        snprintf(pair, size, "%s=%s", name, value);
        if (!at_attribute_valid(pair) || s->nattributes == AT_MAX_ATTRIBUTES) {
            at_config_invalid("attributes", "has a name or value that is not an ID (small letters, digits, dots, dashes), or too many");
        }
        s->attributes[s->nattributes++] = pair;
    }
}

/**
 * Reads the settings about what this node offers.
 */
static void read_offer(void) {
    at_worker_settings *s      = at_worker_settings_get();
    const char         *cpu    = at_config_text("cpu");
    const char         *memory = at_config_text("memory");
    if (cpu && !at_parse_cpu(cpu)) {
        at_config_invalid("cpu", "is not a number of CPUs, such as 2 or 0.5");
    }
    if (memory && !at_parse_memory(memory)) {
        at_config_invalid("memory", "is not a size, such as 4g");
    }

    s->total.cpu_milli = cpu ? at_parse_cpu(cpu) : s->total.cpu_milli;
    s->total.memory    = memory ? at_parse_memory(memory) : s->total.memory;

    for (size_t i = 0; i < at_config_count("volumes"); i++) {
        const char *name = NULL;
        const char *path = at_config_item("volumes", i, &name);
        add_volume(name, path);
    }
}

/**
 * Reads the settings about addresses, and how long containers are kept.
 */
static void read_network(void) {
    at_worker_settings *s       = at_worker_settings_get();
    const char         *address = at_config_text("address");
    const char         *keep    = at_config_text("keep");
    if (address && !is_ip(address)) {
        at_config_invalid("address", "is not an IP address");
    }
    s->address = address ? address : s->address;
    s->keep_ms = keep ? strtoull(keep, NULL, 10) * 1000 : s->keep_ms;

    for (size_t i = 0; i < at_config_count("dns"); i++) {
        const char *dns = at_config_item("dns", i, NULL);
        if (!is_ip(dns) || s->ndns == AT_DNS_MAX) {
            at_config_invalid("dns", "has something that is not an IP address, or too many");
        }
        s->dns[s->ndns++] = dns;
    }
}

/**
 * Reads the settings: those in the folder's config.json, or the defaults.
 * Exits if they are not valid.
 */
static void read_settings(void) {
    at_worker_settings *s    = at_worker_settings_get();
    const char         *name = at_config_text("name");
    if (name && !at_id_valid(name)) {
        at_config_invalid("name", "is not an ID: small letters, digits, dots and dashes");
    }
    if (name) {
        snprintf(s->node, sizeof s->node, "%s", name);
    }

    /* The masters, or the one on this machine. */
    for (size_t i = 0; i < at_config_count("masters") && s->nmasters < sizeof s->masters / sizeof *s->masters; i++) {
        s->masters[s->nmasters++] = at_config_item("masters", i, NULL);
    }
    if (!s->nmasters) {
        s->masters[s->nmasters++] = "127.0.0.1:7400";
    }

    read_offer();
    read_attributes();
    read_network();
}

/**
 * Finds the container system that the settings name, or Docker.
 * @return  it
 */
static const at_runtime *read_runtime(void) {
    const char       *name = at_config_text("runtime");
    const at_runtime *r    = at_runtime_find(name ? name : "docker");
    if (!r) {
        char why[256];
        snprintf(why, sizeof why, "is not a container system that Atlas knows: %s", at_runtime_names());
        at_config_invalid("runtime", why);
    }
    return r;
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
 * @return      the exit status
 */
int at_worker_main(void) {
    /* The node is named after the machine, unless its settings say otherwise. */
    const char *tls_dir   = at_config_path("tls");
    char        host[256] = "";
    size_t      host_len  = sizeof host;
    uv_os_gethostname(host, &host_len);
    at_worker_copy_id(at_worker_settings_get()->node, host);
    read_settings();
    offer_lookup(tls_dir);

    at_worker_open(tls_dir, read_runtime());
    uv_loop_t  *loop = at_worker_loop();
    uv_signal_t sigint, sigterm;
    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    /* It begins by asking the container system about this machine. */
    at_poll_init();
    at_startup_begin();
    at_net_run(at_worker_net());

    at_log("stopping; containers keep running");
    if (at_worker_client()) {
        at_client_stop(at_worker_client());
    }
    at_runtime_close();
    at_poll_close();
    at_startup_close();
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);

    at_worker_close();
    at_tasks_remove_all();
    return at_install_status(at_worker_status());
}
