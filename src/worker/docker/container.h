/* What Docker says of a container, as far as the worker needs it: whether it
 * still runs, has stopped, or is on its way out; and its ID, by which the
 * worker asks Docker about it, whatever its name. */
#ifndef ATLAS_CONTAINER_H
#define ATLAS_CONTAINER_H

#define AT_CONTAINER_ID_LEN 64 /* hexadecimal digits */

enum at_container_state {
    AT_CONTAINER_GONE,    /* Docker has no such container */
    AT_CONTAINER_RUNNING, /* it runs, or is paused or restarting */
    AT_CONTAINER_STOPPED, /* it has ended, or never started */
    AT_CONTAINER_REMOVING /* it is being removed: soon gone, and not an end of its own */
};

int at_container_state(const char *status);
int at_container_id_valid(const char *id);

#endif
