/* Rules of the cluster state. No I/O and no clock, so they can run inside the
 * Raft state machine and give every master the same answer. */
#ifndef ATLAS_STATE_H
#define ATLAS_STATE_H

#include "atlas/msg.h"

/* ---- task states ----
 *
 *   claimed -> starting -> running -> exited | failed | lost
 *
 * Tasks only move forward, and may skip steps: an agent that was disconnected
 * reports only where a task ended up. The last three are final. A lost task
 * stays lost even if its node returns, because its scheduler may already have
 * replaced it. */
enum at_transition { AT_TRANSITION_INVALID, AT_TRANSITION_SAME, AT_TRANSITION_CHANGED };
int at_task_transition(int from, int to);
int at_task_final(int state);
const char *at_task_state_name(int state);

/* ---- fencing ----
 *
 * Each identity (role + ID) has an epoch. A new instance asks for epoch 0 and
 * gets the next one, which fences off every older instance. */
typedef struct at_fence at_fence;
at_fence *at_fence_create(void);
void at_fence_free(at_fence *f);

/* Returns AT_OK and the granted epoch, or AT_ERR_FENCED. An epoch higher than
 * any we know is believed: we may have lost our state, the peer has not. */
int at_fence_admit(at_fence *f, int role, const char *id, uint64_t epoch, uint64_t *granted);
/* Is this still the newest instance? Check it when applying a claim. */
int at_fence_current(const at_fence *f, int role, const char *id, uint64_t epoch);

#endif
