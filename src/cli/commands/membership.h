/* Changing who belongs to the cluster: removing a node, a master or a manager
 * that is gone, and trusting a node that a recovery could not verify. See
 * docs/setup.md and docs/recovery.md. */
#ifndef ATLAS_MEMBERSHIP_H
#define ATLAS_MEMBERSHIP_H

#include "cli/commands/admin.h"

const at_command *at_membership_parse(int argc, char **argv);

#endif
