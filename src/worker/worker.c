#include "worker/worker.h"

#include "core/util.h"

#include <string.h>
#include <uv.h>

static at_net            *net;
static at_docker         *docker;
static at_client         *client; /* NULL until Docker has been asked about this machine */
static int                exit_status;
static at_worker_settings settings = { .keep_ms = 600000 };

/**
 * Tells what this node is and offers. The options fill it in, and Docker what
 * they leave out.
 * @return  the settings
 */
at_worker_settings *at_worker_settings_get(void) {
    return &settings;
}

/**
 * Finds a volume that this node offers.
 * @param name  its name
 * @return      the path of its file or directory, or NULL
 */
const char *at_worker_volume(const char *name) {
    for (uint32_t i = 0; i < settings.nvolumes; i++) {
        if (strcmp(settings.volumes[i], name) == 0) {
            return settings.volume_paths[i];
        }
    }
    return NULL;
}

/**
 * Turns text into a valid ID, leaving out what does not belong in one.
 * @param out  set to the ID
 * @param s    the text, or NULL
 */
void at_worker_copy_id(char out[AT_ID_MAX + 1], const char *s) {
    size_t n = 0;
    for (; s && *s && n < AT_ID_MAX; s++) {
        char c     = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        int  alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (alnum || (n && (c == '.' || c == '_' || c == '-'))) {
            out[n++] = c;
        }
    }

    out[n] = 0;
    if (!n) {
        strcpy(out, "unknown");
    }
}

/**
 * Opens the network, with our certificates if there are any, and Docker.
 * @param tls_dir      the folder with the certificates, or NULL
 * @param docker_path  Docker's socket or named pipe, or NULL for the usual one
 */
void at_worker_open(const char *tls_dir, const char *docker_path) {
    net    = at_open_net(tls_dir);
    docker = at_docker_create(at_net_loop(net), docker_path);
}

/**
 * Frees what is shared, once the loop has ended.
 */
void at_worker_close(void) {
    at_net_destroy(net);
    at_client_free(client);
    at_docker_free(docker);
}

/**
 * Tells the network.
 * @return  the network
 */
at_net *at_worker_net(void) {
    return net;
}

/**
 * Tells the event loop.
 * @return  the loop
 */
struct uv_loop_s *at_worker_loop(void) {
    return at_net_loop(net);
}

/**
 * Tells how to reach Docker.
 * @return  Docker
 */
at_docker *at_worker_docker(void) {
    return docker;
}

/**
 * Tells the cluster's name, from the CA.
 * @return  the name
 */
const char *at_worker_cluster(void) {
    return at_net_cluster(net);
}

/**
 * Tells the session with the masters. It exists before anything can send to
 * the masters: messages from them arrive through it, and the poll starts after
 * it. Only shutdown can come before it.
 * @return  the session, or NULL before it has started
 */
at_client *at_worker_client(void) {
    return client;
}

/**
 * Keeps the session with the masters.
 * @param c  the session
 */
void at_worker_set_client(at_client *c) {
    client = c;
}

/**
 * Stops the worker: the event loop ends. Containers keep running.
 */
void at_worker_stop(void) {
    at_net_stop(net);
}

/**
 * Stops the worker, which then exits with a failure.
 */
void at_worker_fail(void) {
    exit_status = 1;
    at_net_stop(net);
}

/**
 * Tells the exit status.
 * @return  the status
 */
int at_worker_status(void) {
    return exit_status;
}
