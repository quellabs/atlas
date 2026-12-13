/* Upgrades: the version in which the masters save, and the servers that the
 * rollout upgrades. A newer version is used once every master knows it and
 * nobody needs to go back to the program from before. See docs/upgrade.md. */
#ifndef ATLAS_VERSION_H
#define ATLAS_VERSION_H

#include <stdint.h>

void at_version_start(void);
int  at_version_get(void *ctx);
void at_version_raise(uint64_t now);
void at_version_reset(void);

#endif
