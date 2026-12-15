/* Upgrading a cluster: the leader gives all servers a new program, one after
 * the other: first the other masters, then the workers, then the processes of
 * the supervisors and names managers, and at last itself. See docs/upgrade.md. */
#ifndef ATLAS_ROLLOUT_H
#define ATLAS_ROLLOUT_H

#include "atlas/session.h"

/* A part of Atlas somewhere, as the leader sees it. A master or worker is
 * connected with a session; a supervisor or names manager is a process that
 * has registered with the leader (master/api/processes.h). */
typedef struct {
    int               role;
    const char       *id;
    const char       *process; /* the number of a manager's process; else "" */
    const char       *address; /* where a manager's process is; else "" */
    at_peer          *peer;    /* a session; NULL if there is none */
    const void       *link;    /* how it is connected: its session or its registration; NULL if it is not, or is us */
    const at_program *program; /* what it runs; NULL if it is not connected */
    int               us;
    int               ready; /* it does its work */
} at_rollout_server;

typedef struct {
    at_net *net;
    /* Lists all servers; the list is to be freed. */
    at_rollout_server *(*servers)(size_t *n);
    /* Tells the version of what the masters save, or 0. */
    int (*version)(void);
    /* Stops this master, to be started again as the new program. */
    void (*restart)(void);
    /* Orders a process that is connected without a session to upgrade. */
    void (*order)(const void *link, const at_buf *program);
    /* A new upgrade begins: processes that are away no longer count. */
    void (*begin)(void);
} at_rollout_host;

void     at_rollout_start(const at_rollout_host *host);
void     at_rollout_stop(void);
int      at_rollout_message(at_peer *p, const at_frame *f);
void     at_rollout_closed(const void *link);
void     at_rollout_refused(const void *link, const char *why);
uint32_t at_rollout_read(const at_piece *want, uint8_t *data);
void     at_rollout_tick(int leading);
int      at_rollout_settled(void);

#endif
