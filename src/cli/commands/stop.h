/* atlas stop: stopping any task, as an admin may; and how the state of a task
 * is told. */
#ifndef ATLAS_STOP_H
#define ATLAS_STOP_H

#include "cli/commands/admin.h"

const at_command *at_stop_parse(int argc, char **argv);
void              at_stop_print(const at_task_info *t);

#endif
