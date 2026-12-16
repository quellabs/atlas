/* Rules of the cluster state. No I/O and no clock, so they can run inside the
 * Raft state machine and give every master the same answer. */
#ifndef ATLAS_STATE_H
#define ATLAS_STATE_H

#include "atlas/msg.h"

/* ---- task states ----
 *
 *   claimed -> starting -> running -> exited | failed | lost
 *
 * Tasks only move forward, and may skip steps: a worker that was disconnected
 * reports only where a task ended up. The last three are final. A lost task
 * stays lost even if its node returns, because its manager may already have
 * replaced it. */
enum at_transition {
    AT_TRANSITION_INVALID,
    AT_TRANSITION_SAME,
    AT_TRANSITION_CHANGED
};

int         at_task_transition(int from, int to);
int         at_task_final(int state);
const char *at_task_state_name(int state);

/* ---- fencing ----
 *
 * Each identity (role + ID) has an epoch. A new instance asks for epoch 0 and
 * gets the next one, which fences off every older instance. A manager that an
 * admin removed keeps its entry, marked as removed until it is let in again. */
typedef struct at_fence at_fence;
at_fence               *at_fence_create(void);
void                    at_fence_free(at_fence *f);

int  at_fence_admit(at_fence *f, int role, const char *id, uint64_t epoch, uint64_t *granted);
int  at_fence_current(const at_fence *f, int role, const char *id, uint64_t epoch);
int  at_fence_get(const at_fence *f, size_t i, int *role, const char **id, uint64_t *epoch);
void at_fence_set_removed(at_fence *f, int role, const char *id, int removed);
int  at_fence_removed(const at_fence *f, int role, const char *id);

#endif
