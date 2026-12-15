/* Raft: how the masters agree on one list of records. See docs/raft.md.
 *
 * Nothing here does input or output, or knows what time it is. Whoever uses it
 * (the host) tells it what happens and does what it asks, through callbacks,
 * which must not call back into it.
 *
 * The host stores things in the order it is asked to, and may take its time,
 * but must hold messages back until what they say is true even after a crash:
 *  - appends and snapshots, until the last vote stored before them is on disk;
 *  - any other message, until everything stored before it is. */
#ifndef ATLAS_RAFT_H
#define ATLAS_RAFT_H

#include "raft/log.h"

#define AT_RAFT_TICK_MS 100

typedef struct at_raft at_raft;

typedef struct {
    char id[AT_ID_MAX + 1];
    char addr[AT_ADDR_MAX + 1];
    char api[AT_ADDR_MAX + 1]; /* where managers reach it */
    int  voter;
} at_raft_member;

typedef struct {
    uint64_t       cluster;
    at_raft_member members[AT_MAX_MASTERS];
    size_t         n; /* 0 = we are not part of a cluster yet */
} at_raft_members;

/* All are required. */
typedef struct {
    void (*send)(const at_raft_message *m, void *ctx);
    void (*store_vote)(uint64_t term, const char *vote, void *ctx);
    /* Replaces any entry that has this number, and all that follow it. */
    void (*store_entry)(uint64_t index, const at_entry *e, void *ctx);
    /* Replace everything stored by what at_raft_save gives; that, and
     * at_raft_entry, may be called here. */
    void (*store_all)(void *ctx);
    /* A committed entry of any kind, in order. */
    void (*apply)(uint64_t index, const at_entry *e, void *ctx);
    /* Adds the whole state to a buffer, as it is after the last apply. */
    void (*save)(at_buf *out, void *ctx);
    /* Replaces the whole state. */
    void     (*restore)(const uint8_t *data, size_t len, void *ctx);
    uint32_t (*random)(void *ctx);
    /* Something people should know. */
    void (*tell)(const char *text, void *ctx);
} at_raft_host;

at_raft *at_raft_create(const char *id, const at_raft_host *host, void *ctx);
void     at_raft_free(at_raft *r);

/* At the start, what was stored, in the same order. Both return 0 if it makes
 * no sense. The state that goes with a snapshot is for the host to restore. */
void at_raft_load_vote(at_raft *r, uint64_t term, const char *vote);
int  at_raft_load_snapshot(at_raft *r, uint64_t index, uint64_t term, const uint8_t *members, size_t len);
int  at_raft_load_entry(at_raft *r, uint64_t index, const at_entry *e);
void at_raft_init(at_raft *r, uint64_t cluster, const char *addr, const char *api);
void at_raft_restart(at_raft *r, uint64_t cluster, const char *addr, const char *api, const uint8_t *data, size_t len);

void at_raft_tick(at_raft *r);
void at_raft_receive(at_raft *r, const char *from, const at_raft_message *m);
void at_raft_stored(at_raft *r, uint64_t index, uint64_t term);

uint64_t    at_raft_propose(at_raft *r, const uint8_t *data, size_t len);
const char *at_raft_add(at_raft *r, const char *id, const char *addr, const char *api, uint64_t *index);
const char *at_raft_remove(at_raft *r, const char *id, uint64_t *index);
const char *at_raft_rejoin(at_raft *r, const char *id, const char *addr, const char *api, uint64_t *index);
const char *at_raft_set_api(at_raft *r, const char *id, const char *api, uint64_t *index);

/* What to store instead of everything stored so far: the vote, a snapshot of
 * the state after entry *index, and the entries after that. */
typedef struct {
    uint64_t    term;
    const char *vote;
    uint64_t    index, index_term, last;
    at_buf      members; /* to be freed */
} at_raft_saved;

void            at_raft_save(const at_raft *r, at_raft_saved *s);
const at_entry *at_raft_entry(const at_raft *r, uint64_t index);
void            at_raft_trim(at_raft *r, uint64_t keep);

int                    at_raft_leading(const at_raft *r);
int                    at_raft_removed(const at_raft *r);
int                    at_raft_gone(const at_raft *r, const char *id, uint64_t cluster);
int                    at_raft_is_leader(const at_raft *r);
const char            *at_raft_leader(const at_raft *r);
uint64_t               at_raft_term(const at_raft *r);
uint64_t               at_raft_applied(const at_raft *r);
const at_raft_members *at_raft_list(const at_raft *r);
int                    at_raft_heard(const at_raft *r, const char *id);

#endif
