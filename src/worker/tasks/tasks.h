/* The tasks of this node, each with its container. A task is added when the
 * master sends it, or when a container that a previous run left behind is
 * taken over; it is forgotten once its container has gone. Changes of state
 * are told to the master. */
#ifndef ATLAS_TASKS_H
#define ATLAS_TASKS_H

#include "atlas/msg.h"
#include "worker/docker/container.h"
#include "worker/docker/docker.h"

#define AT_TASK_NAME_MAX (3 * AT_ID_MAX + 17) /* atlas-CLUSTER-OWNER-T-ID */

typedef struct at_worker_task {
    struct at_worker_task *next;
    char                   owner[AT_ID_MAX + 1], id[AT_ID_MAX + 1];
    char                   name[AT_TASK_NAME_MAX];             /* of the container, as Atlas names it */
    char                   container[AT_CONTAINER_ID_LEN + 1]; /* its ID, from Docker's list; "" until then, when its name is used */
    at_arena               arena;
    at_task                spec;   /* image is NULL if we found the container and were not sent the task */
    char                  *record; /* what it is, see docker/label.h; or NULL if the container does not tell */
    uint8_t                state;
    int32_t                exit_code;
    char                   message[512];
    uint8_t                health; /* enum at_health */
    int                    busy;   /* a Docker request is in progress; do not free */
    int                    pulled;
    uint64_t               login_id; /* it waits for a login, which it asked for with this ID; or 0 */
    int                    stop;
    int                    forgotten;  /* the master has recorded how it ended */
    int                    unchecked;  /* taken over at startup: Docker has not told yet whether it still runs */
    uint64_t               forget_at;  /* when to remove the container */
    uint64_t               settled_at; /* older container lists do not apply */
} at_worker_task;

at_worker_task *at_tasks_first(void);
size_t          at_tasks_count(void);
int             at_tasks_unchecked(void);
void            at_tasks_set_container(at_worker_task *t, const char *id);
const char     *at_tasks_container(const at_worker_task *t);
at_worker_task *at_tasks_find(const char *owner, const char *id);
at_worker_task *at_tasks_add(const char *owner, const char *id);
void            at_tasks_remove(at_worker_task *t);
void            at_tasks_remove_all(void);
at_task_status  at_tasks_status(const at_worker_task *t);
void            at_tasks_send_status(const at_task_status *s);
void            at_tasks_set_state(at_worker_task *t, uint8_t state, int32_t exit_code, const char *message);
void            at_tasks_set_health(at_worker_task *t, uint8_t health);
void            at_tasks_idle(at_worker_task *t);
void            at_tasks_request(at_worker_task *t, const char *method, const char *suffix, uint32_t timeout, at_docker_cb cb);
void            at_tasks_discard(at_worker_task *t);

#endif
