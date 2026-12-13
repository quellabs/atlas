/* What only an admin may ask: about masters, managers, nodes, blocks, logins
 * for registries and recoveries. This module hands each question to the
 * module that answers it, and removes nodes that are gone. */
#ifndef ATLAS_ADMINS_H
#define ATLAS_ADMINS_H

#include "master/peers/peers.h"

int at_admins_message(at_link *l, const at_frame *f, at_arena *arena);

#endif
