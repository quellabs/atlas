#include "worker/tasks/tasks.h"

#include "atlas/state.h"
#include "core/util.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

static at_worker_task *tasks;

/**
 * Tells the first task; the others follow by their next.
 * @return  the task, or NULL
 */
at_worker_task *at_tasks_first(void) {
    return tasks;
}

/**
 * Counts the tasks, which is how many containers of Atlas this node has.
 * @return  how many
 */
size_t at_tasks_count(void) {
    size_t n = 0;
    for (const at_worker_task *t = tasks; t; t = t->next) {
        n++;
    }
    return n;
}

/**
 * Notes the ID of a task's container, as the list of the container system gives it. From then on
 * the system is asked about the container by its ID, whatever its name.
 * @param t   the task
 * @param id  the ID; NULL, or one that is too long, is ignored
 */
void at_tasks_set_container(at_worker_task *t, const char *id) {
    if (id && strlen(id) < sizeof t->container) {
        snprintf(t->container, sizeof t->container, "%s", id);
    }
}

/**
 * Tells how to name a task's container to the container system: by its ID once that is
 * known, and until then by the name that Atlas gave it.
 * @param t  the task
 * @return   the ID or the name
 */
const char *at_tasks_container(const at_worker_task *t) {
    return t->container[0] ? t->container : t->name;
}

/**
 * Checks whether the container system has yet to tell whether a container that was taken
 * over at startup still runs.
 * @return  nonzero if it has, for one or more
 */
int at_tasks_unchecked(void) {
    for (const at_worker_task *t = tasks; t; t = t->next) {
        if (t->unchecked) {
            return 1;
        }
    }
    return 0;
}

/**
 * Finds a task.
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @return       the task, or NULL
 */
at_worker_task *at_tasks_find(const char *owner, const char *id) {
    for (at_worker_task *t = tasks; t; t = t->next) {
        if (strcmp(t->id, id) == 0 && strcmp(t->owner, owner) == 0) {
            return t;
        }
    }
    return NULL;
}

/**
 * Adds a task, without starting anything.
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @return       the new task
 */
at_worker_task *at_tasks_add(const char *owner, const char *id) {
    at_worker_task *t = at_xcalloc(1, sizeof *t);
    snprintf(t->owner, sizeof t->owner, "%s", owner);
    snprintf(t->id, sizeof t->id, "%s", id);

    /* IDs have no capitals, so this cannot clash with another owner and ID;
     * the cluster keeps it apart from those of another cluster's worker on
     * this machine. */
    snprintf(t->name, sizeof t->name, "atlas-%s-%s-T-%s", at_worker_cluster(), owner, id);
    t->next = tasks;
    tasks   = t;
    return t;
}

/**
 * Forgets a task. Nothing may be in progress for it.
 * @param t  the task
 */
void at_tasks_remove(at_worker_task *t) {
    at_worker_task **at = &tasks;
    while (*at != t) {
        at = &(*at)->next;
    }
    *at = t->next;
    at_arena_free(&t->arena);
    free(t->record);
    free(t);
}

/**
 * Forgets all tasks, when the worker stops. Their containers keep running.
 */
void at_tasks_remove_all(void) {
    while (tasks) {
        at_tasks_remove(tasks);
    }
}

/**
 * Describes a task's state for the master. A task with a health check that
 * the container system has not told about yet is of unknown health.
 * @param t  the task
 * @return   the status, which points into the task
 */
at_task_status at_tasks_status(const at_worker_task *t) {
    at_task_status s = {
        { t->owner, t->id },
        t->state,
        t->exit_code,
        t->message,
        t->health
    };
    if (t->spec.ncheck && s.health == AT_HEALTH_UNCHECKED) {
        s.health = AT_HEALTH_UNKNOWN;
    }
    return s;
}

/**
 * Sends a task's status to the master. If we are disconnected it is dropped:
 * the report after reconnecting covers it.
 * @param s  the status
 */
void at_tasks_send_status(const at_task_status *s) {
    at_buf b = { 0 };
    if (at_encode_task_status(&b, s) == AT_OK) {
        at_client_send(at_worker_client(), AT_MSG_TASK_STATUS, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Moves a task to another state and tells the master. Does nothing if it
 * cannot move there.
 * @param t          the task
 * @param state      the new state
 * @param exit_code  the container's exit code, if it ended
 * @param message    the reason, or ""
 */
void at_tasks_set_state(at_worker_task *t, uint8_t state, int32_t exit_code, const char *message) {
    t->settled_at = uv_hrtime();
    if (at_task_transition(t->state, state) != AT_TRANSITION_CHANGED) {
        return;
    }

    t->state     = state;
    t->exit_code = exit_code;
    snprintf(t->message, sizeof t->message, "%s", message);
    at_log("task %s/%s is %s%s%s", t->owner, t->id, at_task_state_name(state), *message ? ": " : "", message);
    at_task_status s = at_tasks_status(t);
    at_tasks_send_status(&s);
}

/**
 * Notes how the health check of a task went, and tells the master if that has
 * changed.
 * @param t       the task
 * @param health  an at_health
 */
void at_tasks_set_health(at_worker_task *t, uint8_t health) {
    if (t->state != AT_TASK_RUNNING || t->health == health) {
        return;
    }

    t->health = health;
    if (health == AT_HEALTH_BAD) {
        at_log("task %s/%s fails its health check", t->owner, t->id);
    }
    at_task_status s = at_tasks_status(t);
    at_tasks_send_status(&s);
}

/**
 * Notes that no call to the container system is under way for a task any
 * more.
 * @param t  the task
 */
void at_tasks_idle(at_worker_task *t) {
    t->busy       = 0;
    t->settled_at = uv_hrtime();
}

/**
 * Called when a container has been removed. If that failed, the poll tries
 * again.
 * @param outcome  an at_runtime_outcome
 * @param error    what went wrong, or ""
 * @param ctx      the task
 */
static void on_discarded(int outcome, const char *error, void *ctx) {
    (void)outcome;
    (void)error;
    at_tasks_idle(ctx);
}

/**
 * Removes a task's container, also if it runs.
 * @param t  the task
 */
void at_tasks_discard(at_worker_task *t) {
    t->busy = 1;
    at_runtime_get()->remove(at_tasks_container(t), 1, on_discarded, t);
}
