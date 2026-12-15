/* What only an admin may ask: about masters, managers, nodes, blocks, logins
 * for registries and recoveries, and to run a task. This module hands each
 * question to the module that answers it, removes nodes that are gone, and
 * records the tasks that people run. */
#ifndef ATLAS_ADMINS_H
#define ATLAS_ADMINS_H

#include "master/peers/peers.h"

int  at_admins_message(at_link *l, const at_frame *f, at_arena *arena);
void at_admins_tell_executed(uint64_t nonce, const at_claim_result *result);

#endif
