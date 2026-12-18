/* The container system that runs this node's tasks: what the worker asks of
 * it, whichever it is. The worker's "runtime" setting chooses it; for now
 * there is one, Docker (docker/runtime.h). Each call answers through its
 * callback exactly once, mostly later, but possibly before it returns; errors
 * come as text that people read.
 *
 * What a container system must be able to do: keep a few labels with each
 * container (Atlas's record of the task among them, which a recovery needs:
 * see label.h), run a task's health check itself, keep a container that has
 * ended with its output until it is removed, and download images with a
 * login for their registry. */
#ifndef ATLAS_RUNTIME_H
#define ATLAS_RUNTIME_H

#include "atlas/msg.h"

#include <stddef.h>
#include <stdint.h>

#define AT_RUNTIME_ID_MAX 128 /* of a container's ID, as the system gives it */

struct uv_loop_s;
#define AT_RUNTIME_MS 60000 /* how long an ordinary call may take */

enum at_container_state {
    AT_CONTAINER_GONE,    /* there is no such container */
    AT_CONTAINER_CREATED, /* it was created, and never started */
    AT_CONTAINER_RUNNING, /* it runs, or is paused or restarting */
    AT_CONTAINER_STOPPED, /* it has ended */
    AT_CONTAINER_REMOVING /* it is being removed: soon gone, and not an end of its own */
};

/* What this machine has, as the system says. */
typedef struct {
    uint32_t cpu_milli;
    uint64_t memory; /* bytes */
    char     os[AT_ID_MAX + 1], arch[AT_ID_MAX + 1];
    int      makes_paths; /* it creates the directory of a volume that does not exist, rather than refuse */
} at_runtime_info;

/* One of this node's containers, as the system lists them. */
typedef struct {
    const char *id; /* the system's */
    const char *owner, *task;
    const char *record; /* see label.h; or NULL */
    uint8_t     state;  /* enum at_container_state */
    uint8_t     health; /* enum at_health, of a container that runs */
} at_runtime_container;

/* How a container that is no longer running ended. */
typedef struct {
    uint8_t state; /* enum at_container_state */
    int32_t exit_code;
    int     out_of_memory;
} at_runtime_end;

/* What a container is to be: the task, and what the worker adds to it. */
typedef struct {
    const char        *name; /* of the container, unique on this machine */
    const char        *cluster, *node, *owner, *task, *record;
    const at_task     *spec;
    const char *const *sources; /* the path on this machine of each of spec's mounts */
    const char *const *dns;     /* where it looks up names; none = as the system has it */
    size_t             ndns;
} at_runtime_spec;

enum at_runtime_outcome {
    AT_RUNTIME_OK,
    AT_RUNTIME_FAILED,  /* see the error */
    AT_RUNTIME_NO_IMAGE /* create: the image is not on this machine; pull it */
};

/* error is "" on success; it and what the other callbacks get last only
 * during the call. */
typedef void (*at_runtime_done)(int outcome, const char *error, void *ctx);
typedef void (*at_runtime_info_cb)(const at_runtime_info *info, void *ctx); /* NULL: the system cannot be reached */
typedef void (*at_runtime_list_cb)(const at_runtime_container *list, size_t n, int ok, void *ctx);
typedef void (*at_runtime_end_cb)(const at_runtime_end *end, void *ctx); /* NULL: not known now */
typedef void (*at_runtime_logs_cb)(const char *data, size_t len, const char *error, void *ctx);

/* What a container system provides. The container's argument is the ID that
 * the list gave, or else its name. */
typedef struct {
    const char *name;
    int         (*open)(struct uv_loop_s *loop, char *error, size_t size);
    void        (*close)(void);
    void        (*free)(void);
    void        (*info)(at_runtime_info_cb cb, void *ctx);
    void        (*list)(const char *cluster, const char *node, at_runtime_list_cb cb, void *ctx);
    void        (*create)(const at_runtime_spec *s, at_runtime_done cb, void *ctx);
    void        (*start)(const char *container, at_runtime_done cb, void *ctx);
    void        (*inspect)(const char *container, at_runtime_end_cb cb, void *ctx);
    void        (*stop)(const char *container, at_runtime_done cb, void *ctx);              /* within the time that the task's stop_ms gave */
    void        (*remove)(const char *container, int force, at_runtime_done cb, void *ctx); /* force: also one that runs; one that is gone is no failure */
    void        (*logs)(const char *container, uint32_t lines, at_runtime_logs_cb cb, void *ctx);
    void        (*pull)(const char *image, const at_login *login, at_runtime_done cb, void *ctx);
    void        (*check_login)(const at_login *login, at_runtime_done cb, void *ctx);
} at_runtime;

const char       *at_runtime_names(void);
const at_runtime *at_runtime_find(const char *name);
int               at_runtime_open(const at_runtime *r, struct uv_loop_s *loop, char *error, size_t size);
const at_runtime *at_runtime_get(void);
void              at_runtime_close(void);
void              at_runtime_free(void);

#endif
