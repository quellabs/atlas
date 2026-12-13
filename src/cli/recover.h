#ifndef ATLAS_CLI_RECOVER_H
#define ATLAS_CLI_RECOVER_H

#include "cli/settings.h"

int at_recover_command(int argc, char **argv, const char *const *masters, size_t nmasters, const char *tls_dir);

#endif
