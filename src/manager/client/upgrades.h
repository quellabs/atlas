/* How a supervisor or names manager is upgraded with the rest of the cluster
 * (docs/upgrade.md). From its start the process registers with the leading
 * master, on a path of the API of its own (upgrade/register.h), whether it is
 * the active instance of its manager or stands by. When the leader orders it,
 * it fetches the new program, which must be signed by the cluster's CA, and
 * stops; the keeper then starts the new program, which registers again under
 * the same number.
 *
 * This is separate from the subscription: it gives no rights over tasks, and
 * does not depend on them. Without TLS nothing is upgraded, and nothing is
 * registered. */
#ifndef ATLAS_UPGRADES_H
#define ATLAS_UPGRADES_H

#include "atlas/net.h"

void at_upgrades_start(at_net *net, const char *master);
void at_upgrades_ready(void);
void at_upgrades_stop(void);

#endif
