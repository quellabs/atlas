/* Every two seconds the worker compares what Docker has with what it thinks
 * runs, so no exit can be missed for long: a container that has stopped is
 * asked how it ended, and one that is gone makes its task lost. This module
 * also reads Docker's list of containers for startup, and notices when Docker
 * goes away and comes back. */
#ifndef ATLAS_POLL_H
#define ATLAS_POLL_H

#include "worker/docker/docker.h"

#include <yyjson.h>

void        at_poll_init(void);
void        at_poll_start(void);
void        at_poll_close(void);
void        at_poll_list(at_docker_cb cb);
yyjson_doc *at_poll_read_list(int status, const char *body, size_t len);
void        at_poll_docker_away(void);
const char *at_poll_label(yyjson_val *container, const char *key);
uint8_t     at_poll_health(yyjson_val *container);
void        at_poll_count(void);

#endif
