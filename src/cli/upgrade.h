/* "atlas upgrade": gives all servers of the cluster a new program. */
#ifndef ATLAS_CLI_UPGRADE_H
#define ATLAS_CLI_UPGRADE_H

#include "atlas/session.h"

#define AT_UPGRADE_GOES_ON (-1) /* else it is done, and this is the exit status */

void at_upgrade_args(int argc, char **argv);
int  at_upgrade_connected(at_client *c);
int  at_upgrade_message(at_client *c, const at_frame *f);
void at_upgrade_tick(at_client *c);

#endif
