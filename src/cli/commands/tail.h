/* atlas logs: the last lines that a task, or each task of a service, has
 * written. The master asks the task's node for them. */
#ifndef ATLAS_TAIL_H
#define ATLAS_TAIL_H

#include "cli/commands/admin.h"

const at_command *at_tail_parse(int argc, char **argv);

#endif
