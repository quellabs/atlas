/* One of the masters: it keeps the cluster state the same as the others do.
 * Connects Raft (raft/raft.h) to the journal, the network and the state. */
#ifndef ATLAS_REPLICA_H
#define ATLAS_REPLICA_H

#include "atlas/session.h"
#include "master/state/record.h"
#include "raft/raft.h"

typedef struct at_replica at_replica;

/* All are required. Only lead may call back into the replica. */
typedef struct {
    /* Changes the state. Also called for old records, after a start. */
    void (*apply)(const at_record *r, void *ctx);
    /* Exits if an old record shows that the state is not ours to read. This is
     * called at the start, before anything is written. */
    void (*check)(const at_record *r, void *ctx);
    /* Adds the whole state to a buffer, and replaces it by that. */
    void (*save)(at_buf *out, void *ctx);
    void (*restore)(const uint8_t *data, size_t len, void *ctx);
    /* We have become the leader, or are it no longer. */
    void (*lead)(int leading, void *ctx);
    /* The list of masters that is entry `index` has been committed. */
    void (*masters)(uint64_t index, void *ctx);
    /* Sends an AT_MSG_RAFT to a master that has connected to us, if it has. */
    void (*send)(const char *id, const at_buf *b, void *ctx);
    /* Handles another message from a master that we have connected to. */
    void (*message)(at_client *c, const at_frame *f, void *ctx);
    /* Tells which version of the state another master has to know. */
    int (*version)(void *ctx);
    /* Tells whether the certificate at the other end has been blocked. */
    int (*blocked)(const at_conn *c, void *ctx);
} at_replica_handlers;

typedef struct {
    const char *id;          /* our own */
    const char *address;     /* for a new cluster: where others can reach us */
    const char *api;         /* where managers reach us; our record is kept up to date */
    const char *path;        /* of the journal */
    int         new_cluster; /* without a journal: start a new cluster, instead of asking to join one */
    size_t      compact_size;
    /* Without a journal, and not starting a cluster, we ask to join one: see
     * docs/setup.md. */
    uint64_t           instance; /* the one that cluster.json says we belonged to, or 0 */
    const char *const *masters;  /* where to ask */
    size_t             nmasters;
    const char        *join_address; /* where the others reach us, if it was given; or NULL */
    uint16_t           port;         /* else, at which port */
} at_replica_options;

at_replica *at_replica_start(at_net *net, const at_replica_options *o, const at_replica_handlers *h, void *ctx);
void        at_replica_compact(at_replica *r);
void        at_replica_check_links(at_replica *r);
void        at_replica_stop(at_replica *r);
void        at_replica_free(at_replica *r);

int  at_replica_propose(at_replica *r, const at_record *record);
void at_replica_receive(at_replica *r, const char *from, const at_frame *f);
int  at_replica_gone(const at_replica *r, const char *id, uint64_t cluster);

int         at_replica_leading(const at_replica *r);
int         at_replica_has_leader(const at_replica *r);
int         at_replica_removed(const at_replica *r);
void        at_replica_recover(at_replica *r, uint64_t instance, const char *addr, const at_record *record);
const char *at_replica_leader_address(const at_replica *r);
const char *at_replica_leader_api(const at_replica *r);
int         at_replica_heard(const at_replica *r, const char *id);
int         at_replica_list(const at_replica *r, at_buf *out);
const char *at_replica_remove(at_replica *r, const char *id, uint64_t *index);
int         at_replica_join(at_replica *r, const char *id, const at_join *join, const char *from, char *why, size_t size);
void        at_replica_set_api(at_replica *r, const char *id, const char *api);

const at_raft_members *at_replica_members(const at_replica *r);

#endif
