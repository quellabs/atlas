/* atlas execute: runs a task once, as a person, through the admin's session
 * with the masters (AT_MSG_EXECUTE). It chooses the node, waits until the task
 * has ended, and exits with its code. The task does not depend on it: if the
 * command is interrupted, the task goes on. */
#ifndef ATLAS_EXECUTE_H
#define ATLAS_EXECUTE_H

#include "cli/commands/admin.h"

const at_command *at_execute_parse(int argc, char **argv);

#endif
