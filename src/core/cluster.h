/* The cluster state: nodes, tasks, and the rules for changing them.
 *
 * Deterministic: no I/O, no clock, no randomness. Applying the same changes in
 * the same order always gives the same state, which is what lets the journal
 * rebuild it now, and Raft replicate it later. */
#ifndef ATLAS_CLUSTER_H
#define ATLAS_CLUSTER_H

#include "atlas/state.h"

typedef struct {
    char         id[AT_ID_MAX + 1];
    char         os[AT_ID_MAX + 1], arch[AT_ID_MAX + 1];
    uint8_t      status; /* enum at_node_status */
    at_resources total;
    uint64_t     used_cpu, used_memory;
    uint64_t     down_since; /* the master's own clock; not part of the state */
} at_node;

typedef struct {
    at_arena      arena;
    at_task_start spec; /* owner and task, owned by the arena */
    at_node      *node;
    uint8_t       state; /* enum at_task_state */
    int32_t       exit_code;
    char          message[256];
    uint64_t      epoch, seq; /* the claim that created it */
    int           stop;       /* its scheduler wants it stopped */
    uint32_t      grace_ms;
} at_cluster_task;

typedef struct {
    void  (*node_changed)(const at_node *n, void *ctx);
    void  (*task_changed)(const at_cluster_task *t, void *ctx);
    void *ctx;
} at_cluster_events;

typedef struct {
    at_fence         *fence;
    at_node         **nodes;
    at_cluster_task **tasks;
    size_t            nnodes, ntasks, tasks_cap;
    uint64_t          revision; /* raised by the caller for every change it applies */
    at_cluster_events events;
} at_cluster;

at_cluster *at_cluster_create(const at_cluster_events *events);
void        at_cluster_free(at_cluster *c);

at_node         *at_cluster_node(const at_cluster *c, const char *id);
at_cluster_task *at_cluster_find_task(const at_cluster *c, const char *owner, const char *id);

void at_cluster_node_up(at_cluster *c, const char *id, const at_node_report *report);
void at_cluster_node_down(at_cluster *c, const char *id);
void at_cluster_node_lost(at_cluster *c, const char *id);

void at_cluster_task_status(at_cluster *c, const char *node, const at_task_status *s);

at_cluster_task *at_cluster_task_stop(at_cluster *c, const at_task_stop *stop);

void at_cluster_claim(at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim,
                      at_claim_result *result);

#endif
