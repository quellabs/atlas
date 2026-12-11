/* Upgrading a cluster: the leader gives all servers a new program, one after
 * the other: first the other masters, then the workers and managers, and
 * at last itself. See docs/upgrade.md. */
#ifndef ATLAS_ROLLOUT_H
#define ATLAS_ROLLOUT_H

#include "atlas/session.h"

/* A part of Atlas somewhere, as the leader sees it. */
typedef struct {
    int         role;
    const char *id;
    at_peer    *peer; /* NULL if it is not connected, or is us */
    int         us;
    int         ready; /* it does its work */
} at_rollout_server;

typedef struct {
    at_net *net;
    /* Lists all servers; the list is to be freed. */
    at_rollout_server *(*servers)(size_t *n);
    /* Tells the version of what the masters save, or 0. */
    int (*version)(void);
    /* Stops this master, to be started again as the new program. */
    void (*restart)(void);
} at_rollout_host;

void at_rollout_start(const at_rollout_host *host);
void at_rollout_stop(void);
int  at_rollout_message(at_peer *p, const at_frame *f);
void at_rollout_closed(const at_peer *p);
void at_rollout_tick(int leading);
int  at_rollout_settled(void);

#endif
