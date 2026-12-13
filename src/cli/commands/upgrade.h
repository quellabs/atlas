/* atlas upgrade: gives all servers of the cluster a new program, one at a
 * time, or tells which program each has. See docs/upgrade.md. */
#ifndef ATLAS_CLI_UPGRADE_H
#define ATLAS_CLI_UPGRADE_H

#include "cli/commands/admin.h"

const at_command *at_upgrade_parse(int argc, char **argv);

#endif
