/* atlas cert: blocking the certificates of an ID that were lost or stolen,
 * unblocking them, and listing which are blocked. See docs/security.md. */
#ifndef ATLAS_CERTS_H
#define ATLAS_CERTS_H

#include "cli/commands/admin.h"

const at_command *at_certs_parse(int argc, char **argv);

#endif
