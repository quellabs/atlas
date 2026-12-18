/* Every two seconds the worker compares what the container system has with
 * what it thinks runs, so no exit can be missed for long: a container that has
 * stopped is asked how it ended, and one that is gone makes its task lost.
 * This module also lists the containers for startup, and notices when the
 * container system goes away and comes back. */
#ifndef ATLAS_POLL_H
#define ATLAS_POLL_H

#include "worker/runtime.h"

void at_poll_init(void);
void at_poll_start(void);
void at_poll_close(void);
void at_poll_list(at_runtime_list_cb cb);
void at_poll_listed(int ok);
void at_poll_runtime_away(void);
void at_poll_count(void);

#endif
