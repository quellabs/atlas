#include "master/master.h"

#include "core/util.h"

#include <uv.h>
#include "master/peers/watch.h"

static at_net            *net;
static at_server         *server; /* where workers, managers and people connect */
static at_replica        *replica;
static at_cluster        *cluster;
static const char        *tls_dir;
static int                stopping;
static at_replica_options options = { .id = "m1", .path = "atlas.journal", .compact_size = 4u << 20 };

/**
 * Opens the network, with our certificates if there are any.
 * @param dir  the folder with them, or NULL
 */
void at_master_open(const char *dir) {
    tls_dir = dir;
    net     = at_open_net(dir);
}

/**
 * Frees what is shared, once the master has stopped.
 */
void at_master_close(void) {
    at_net_destroy(net);
    at_server_free(server);
    at_replica_free(replica);
    at_cluster_free(cluster);
}

/**
 * Tells the network.
 * @return  the network
 */
at_net *at_master_net(void) {
    return net;
}

/**
 * Tells where workers, managers and people connect.
 * @return  the server, or NULL before it listens
 */
at_server *at_master_server(void) {
    return server;
}

/**
 * Keeps where workers, managers and people connect.
 * @param s  the server
 */
void at_master_set_server(at_server *s) {
    server = s;
}

/**
 * Tells the replica, through which the masters agree.
 * @return  the replica, or NULL before it has started
 */
at_replica *at_master_replica(void) {
    return replica;
}

/**
 * Keeps the replica.
 * @param r  the replica
 */
void at_master_set_replica(at_replica *r) {
    replica = r;
}

/**
 * Tells the master's settings, which the options fill in.
 * @return  the settings
 */
at_replica_options *at_master_options(void) {
    return &options;
}

/**
 * Tells the folder with our certificates.
 * @return  the folder, or NULL if there are none
 */
const char *at_master_tls_dir(void) {
    return tls_dir;
}

/**
 * Tells the cluster state. A snapshot replaces it, so it is not to be kept.
 * @return  the state
 */
at_cluster *at_master_cluster(void) {
    return cluster;
}

/**
 * Replaces the cluster state by one without anything in it. Watchers hear of
 * every change to it.
 */
void at_master_new_cluster(void) {
    at_cluster_events events = { at_watch_node_changed, at_watch_task_changed, NULL };
    at_cluster_free(cluster);
    cluster = at_cluster_create(&events);
}

/**
 * Tells the time of the event loop.
 * @return  milliseconds since some moment
 */
uint64_t at_master_now(void) {
    return uv_now(at_net_loop(net));
}

/**
 * Checks whether we lead the masters.
 * @return  nonzero if we do
 */
int at_master_leading(void) {
    return replica && at_replica_leading(replica);
}

/**
 * Checks whether the master is stopping.
 * @return  nonzero if it is
 */
int at_master_stopping(void) {
    return stopping;
}

/**
 * Stops the master: the event loop ends.
 */
void at_master_stop(void) {
    stopping = 1;
    at_net_stop(net);
}

/**
 * Records a change. It takes effect once most masters have it. If we do not
 * lead any more nothing happens: whoever asked will ask the new leader.
 * @param type  the kind of record, an at_master_record
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 */
void at_master_commit(int type, const char *id, uint64_t num, const void *data, size_t len) {
    at_record r = { (uint16_t)type, num, id, data, len };
    at_replica_propose(replica, &r);
}
