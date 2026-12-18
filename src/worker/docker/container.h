/* What Docker says of a container, as far as the worker needs it: which of
 * the states of worker/runtime.h it is in; and its ID, by which the worker
 * asks Docker about it, whatever its name. */
#ifndef ATLAS_CONTAINER_H
#define ATLAS_CONTAINER_H

#include "worker/runtime.h"

#define AT_CONTAINER_ID_LEN 64 /* hexadecimal digits */

int at_container_state(const char *status);
int at_container_id_valid(const char *id);

#endif
