/* atlas recover: makes a master lead a cluster whose masters are lost, as a
 * new instance of it, with a statement that the CA signs. See
 * docs/recovery.md.
 *
 *   census -> the person confirms -> RECOVER -> nodes report -> Enter -> RECOVERED */
#ifndef ATLAS_CLI_RECOVER_H
#define ATLAS_CLI_RECOVER_H

#include "cli/settings.h"

int at_recover_command(int argc, char **argv, const char *const *masters, size_t nmasters, const char *tls_dir);

#endif
