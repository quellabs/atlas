/* The peers that are connected to this master: workers, managers, admins and
 * other masters. Each has a link, which says what we know of it and what it
 * waits for. This module keeps the list, lets peers in or shuts them out, and
 * hands each message to the module for its role.
 *
 * Most peers use Atlas's binary protocol, through a session. A manager that
 * uses the HTTP API has a stream instead (master/api/api.h). The at_link_*
 * functions work for both, so that the rest of the master does not care. */
#ifndef ATLAS_PEERS_H
#define ATLAS_PEERS_H

#include "atlas/session.h"

/* What only a worker has. */
typedef struct {
    int      reported;   /* it sent its node report */
    int      asked;      /* it is to send its tasks, and then that report again */
    int      unverified; /* it cannot show where some of its containers come from */
    int      trusted;    /* an admin trusts it; its tasks are taken over without proof */
    at_buf  *records;    /* once asked: the tasks that it sent, each an at_task_proof */
    uint8_t *refused;    /* for each of those: it cannot be taken over */
    size_t   nrecords;
    at_buf   report; /* while unverified: its last report */
} at_link_worker;

/* What only an admin has. */
typedef struct {
    uint64_t change, request;           /* the change of masters it waits for, and what it called that */
    at_buf   login;                     /* the login that it wants stored, an at_login; or empty */
    uint64_t login_request;             /* what it called that */
    char     login_node[AT_ID_MAX + 1]; /* the node that checks it, or "" */
} at_link_admin;

/* What only a manager that uses the HTTP API has. */
typedef struct {
    struct at_api_stream *stream;            /* its subscription */
    char                  id[AT_ID_MAX + 1]; /* as its certificate says, or as it said without TLS */
    uint64_t              epoch;             /* 0 until it is let in */
    uint64_t              made;              /* when its certificate was made; 0 without TLS */
    int                   gone;              /* its stream has ended: the link goes soon */
} at_link_api;

/* A connected peer. */
typedef struct at_link {
    struct at_link *next;
    at_peer        *peer; /* NULL for a manager that uses the HTTP API */
    int             role;
    uint64_t        nonce;                  /* matches a pending peer to its R_ADMIT, and an answer to who asked */
    int             watching;               /* it wants to hear of every change: see peers/watch.h */
    int             blocked;                /* it is being disconnected: its certificate does not count any more */
    char            logs_of[AT_ID_MAX + 1]; /* the node it waits for, for the output of a task; or "" */
    at_link_worker  worker;
    at_link_admin   admin;
    at_link_api     api;
} at_link;

const char *at_link_id(const at_link *l);
uint64_t    at_link_epoch(const at_link *l);
void        at_link_address(const at_link *l, char *out, size_t size);
void        at_link_send(const at_link *l, uint16_t type, uint64_t request, const at_buf *b);
void        at_link_reject(at_link *l, int code, const char *where, const char *message);

void     at_peers_start(void);
uint64_t at_peers_nonce(void);
at_link *at_peers_first(void);
int      at_peers_accepted(const at_link *l);
at_link *at_peers_find(int role, const char *id);
at_link *at_peers_worker(const char *node);
at_link *at_peers_asked(uint64_t nonce);
int      at_peers_is_blocked(const at_conn *c, void *ctx);
size_t   at_peers_disconnect_blocked(void);
void     at_peers_outcome(const at_link *l, uint16_t type, uint64_t request, int ok, const char *message);
void     at_peers_tell_asker(uint64_t nonce, uint16_t type, int ok, const char *message);
void     at_peers_to_leader(at_link *l);
at_link *at_peers_api_add(struct at_api_stream *s, const char *id, uint64_t made);
void     at_peers_api_hello(at_link *l, uint64_t epoch, int standby);
void     at_peers_api_closed(at_link *l);
int      at_peers_admitted(at_link *l, uint64_t epoch);
void     at_peers_hello(at_peer *p, uint64_t epoch, void *ctx);
void     at_peers_message(at_peer *p, const at_frame *f, void *ctx);
void     at_peers_closed(at_peer *p, int reason, void *ctx);

#endif
