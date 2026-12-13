/* atlas run and atlas stop: a task that runs once, claimed by the admin as its
 * own manager, and stopping any task. */
#ifndef ATLAS_RUN_H
#define ATLAS_RUN_H

#include "cli/commands/admin.h"

const at_command *at_run_parse(int argc, char **argv);

#endif
