/* The commands that print what the cluster has: atlas pool, nodes, tasks, masters
 * and managers. They change nothing. */
#ifndef ATLAS_LOOK_H
#define ATLAS_LOOK_H

#include "cli/commands/admin.h"

const at_command *at_look_parse(int argc, char **argv);

#endif
