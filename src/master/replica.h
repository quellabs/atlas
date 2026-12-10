/* One of the masters: it keeps the cluster state the same as the others do.
 * Connects Raft (raft/raft.h) to the journal, the network and the state. */
#ifndef ATLAS_REPLICA_H
#define ATLAS_REPLICA_H

#include "master/record.h"

typedef struct at_replica at_replica;

/* The largest message that may become a record: a little less than fits in a
 * frame, so that it fits in other messages. */
#define AT_MAX_RECORD (AT_FRAME_MAX_PAYLOAD - 4096u)

/* All are required. Only lead may call back into the replica. */
typedef struct {
    /* Changes the state. Also called for old records, after a start. */
    void (*apply)(const at_record *r, void *ctx);
    /* Adds the whole state to a buffer, and replaces it by that. */
    void (*save)(at_buf *out, void *ctx);
    void (*restore)(const uint8_t *data, size_t len, void *ctx);
    /* We have become the leader, or are it no longer. */
    void (*lead)(int leading, void *ctx);
    /* The list of masters that is entry `index` has been committed. */
    void (*masters)(uint64_t index, void *ctx);
    /* Sends an AT_MSG_RAFT to a master that has connected to us, if it has. */
    void (*send)(const char *id, const at_buf *b, void *ctx);
} at_replica_handlers;

typedef struct {
    const char *cluster;
    const char *id;      /* our own */
    const char *address; /* for init: where others can reach us */
    const char *path;    /* of the journal */
    int         init;    /* without a journal: start a new cluster */
    int         join;    /* without a journal: wait until we are added to one */
    size_t      compact_size;
} at_replica_options;

at_replica *at_replica_start(at_net *net, const at_replica_options *o, const at_replica_handlers *h, void *ctx);
void        at_replica_stop(at_replica *r);
void        at_replica_free(at_replica *r);

int  at_replica_propose(at_replica *r, const at_record *record);
void at_replica_receive(at_replica *r, const char *from, const at_frame *f);

int         at_replica_leading(const at_replica *r);
const char *at_replica_leader_address(const at_replica *r);
int         at_replica_list(const at_replica *r, at_buf *out);
const char *at_replica_change(at_replica *r, const at_master_change *change, uint64_t *index);

#endif
