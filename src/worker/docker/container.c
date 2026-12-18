#include "worker/docker/container.h"

#include <string.h>

/**
 * Tells what a container's status, as Docker's list and inspect give it,
 * means for its task. A container that is being removed, as `docker rm -f`
 * does, has been killed for that: its exit code says nothing of the task.
 * @param status  the status, such as "running" or "exited"; or NULL if there
 *                is no container
 * @return        an at_container_state
 */
int at_container_state(const char *status) {
    if (!status) {
        return AT_CONTAINER_GONE;
    }
    if (strcmp(status, "removing") == 0) {
        return AT_CONTAINER_REMOVING;
    }
    if (strcmp(status, "created") == 0) {
        return AT_CONTAINER_CREATED;
    }

    /* Docker's other statuses: running, paused, restarting, exited and dead
     * (the Engine API's ContainerState). */
    if (strcmp(status, "exited") == 0 || strcmp(status, "dead") == 0) {
        return AT_CONTAINER_STOPPED;
    }
    return AT_CONTAINER_RUNNING;
}

/**
 * Checks whether a container's ID is one that Docker gives: 64 lowercase
 * hexadecimal digits. Only such an ID goes into a request's path.
 * @param id  the ID, or NULL
 * @return    nonzero if it is valid
 */
int at_container_id_valid(const char *id) {
    if (!id || strlen(id) != AT_CONTAINER_ID_LEN) {
        return 0;
    }
    return strspn(id, "0123456789abcdef") == AT_CONTAINER_ID_LEN;
}
