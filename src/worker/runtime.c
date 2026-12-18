#include "worker/runtime.h"

#include "worker/docker/runtime.h"

#include <string.h>

static const at_runtime *current;

/* The container systems that the worker knows. */
static const at_runtime *(*const known[])(void) = { at_docker_runtime };

/**
 * Names the container systems that the worker knows, for a person who named
 * another.
 * @return  their names
 */
const char *at_runtime_names(void) {
    return "docker";
}

/**
 * Finds a container system by its name.
 * @param name  its name, such as "docker"
 * @return      it, or NULL if the worker does not know it
 */
const at_runtime *at_runtime_find(const char *name) {
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        if (strcmp(known[i]()->name, name) == 0) {
            return known[i]();
        }
    }
    return NULL;
}

/**
 * Starts using a container system, for good.
 * @param r      the system
 * @param loop   the loop
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero on success
 */
int at_runtime_open(const at_runtime *r, struct uv_loop_s *loop, char *error, size_t size) {
    current = r;
    return r->open(loop, error, size);
}

/**
 * Tells the container system in use.
 * @return  it
 */
const at_runtime *at_runtime_get(void) {
    return current;
}

/**
 * Stops the calls that are under way, once the loop has ended.
 */
void at_runtime_close(void) {
    if (current) {
        current->close();
    }
}

/**
 * Frees what the container system kept.
 */
void at_runtime_free(void) {
    if (current) {
        current->free();
    }
    current = NULL;
}
