/* atlas account add NAME, atlas account remove NAME and atlas accounts: the
 * accounts that log in to the web page. */
#ifndef ATLAS_CLI_ACCOUNTS_H
#define ATLAS_CLI_ACCOUNTS_H

#include "cli/commands/admin.h"

const at_command *at_accounts_parse(int argc, char **argv);

#endif
