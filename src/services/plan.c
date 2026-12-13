#include "services/plan.h"

#include "atlas/state.h"

#include <stdio.h>
#include <string.h>

/**
 * Checks whether a task belongs to a service, ended or not.
 * @param t      the task
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @return       nonzero if it does
 */
static int is_of(const at_view_task *t, const char *owner, const at_service *s) {
    return strcmp(t->info.status.task.owner, owner) == 0 && strcmp(t->info.group, s->task.group) == 0;
}

/**
 * Checks whether a task is a copy of a service, and has not ended.
 * @param t      the task
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @return       nonzero if it is
 */
static int is_copy(const at_view_task *t, const char *owner, const at_service *s) {
    return !at_task_final(t->info.status.state) && is_of(t, owner, s);
}

/**
 * Checks whether a copy that was lost with its node still holds its place:
 * its service must not overlap, and the node may still be running it. That
 * ends once the node is back, whose worker then stops it, or is removed.
 * @param v  the view
 * @param t  the copy
 * @param s  its service, or NULL if there is none
 * @return   nonzero if it does
 */
int at_plan_holds(const at_view *v, const at_view_task *t, const at_service *s) {
    const at_view_node *n = at_view_find_node(v, t->info.node);
    return s && !s->overlap && t->info.status.state == AT_TASK_LOST && n && n->info.status != AT_NODE_UP && n->info.status != AT_NODE_REMOVED;
}

/**
 * Checks whether a copy is as it should be: made from the service's current
 * description, going by its ID, and not to be replaced.
 * @param t  the copy
 * @param s  the service
 * @return   nonzero if it is
 */
int at_plan_is_current(const at_view_task *t, const at_service *s) {
    char prefix[AT_ID_MAX + 1];
    int  n = snprintf(prefix, sizeof prefix, "%s.%s.", s->task.group, s->hash);
    return !t->outdated && strncmp(t->info.status.task.id, prefix, (size_t)n) == 0;
}

/**
 * Counts the copies of a service on a node, also those that are stopping.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param node   the node's ID
 * @return       the number of copies
 */
static size_t copies_on(const at_view *v, const char *owner, const at_service *s, const char *node) {
    size_t n = 0;
    for (size_t i = 0; i < v->ntasks; i++) {
        n += is_copy(v->tasks[i], owner, s) && strcmp(v->tasks[i]->info.node, node) == 0;
    }
    return n;
}

/**
 * Checks whether a copy runs, as far as we know.
 * @param t  the copy
 * @return   nonzero if it does
 */
static int is_running(const at_view_task *t) {
    return t->info.status.state == AT_TASK_RUNNING;
}

/**
 * Checks whether a copy has run for long enough to trust it.
 * @param t    the copy
 * @param now  the time
 * @return     nonzero if it has
 */
static int has_settled(const at_view_task *t, uint64_t now) {
    return t->running_since && now - t->running_since >= AT_SETTLE_MS;
}

/**
 * Checks whether a copy passes its health check, if it has one.
 * @param t  the copy
 * @return   nonzero if it does
 */
int at_plan_is_healthy(const at_view_task *t) {
    uint8_t health = t->info.status.health;
    return health == AT_HEALTH_UNCHECKED || health == AT_HEALTH_GOOD;
}

/**
 * Checks whether a copy is known not to work, or not yet, though its node is
 * connected. Stopping it takes nothing away.
 * @param v  the view
 * @param t  the copy
 * @return   nonzero if so
 */
static int is_useless(const at_view *v, const at_view_task *t) {
    const at_view_node *n = at_view_find_node(v, t->info.node);
    return (!is_running(t) || t->info.status.health == AT_HEALTH_BAD) && n && n->info.status == AT_NODE_UP;
}

/**
 * Checks whether a copy is known to run well.
 * @param v    the view
 * @param t    the copy
 * @param now  the time
 * @return     nonzero if it is
 */
static int is_well(const at_view *v, const at_view_task *t, uint64_t now) {
    const at_view_node *n = at_view_find_node(v, t->info.node);
    return is_running(t) && at_plan_is_healthy(t) && has_settled(t, now) && n && n->info.status == AT_NODE_UP;
}

/**
 * Rates how well a copy can be missed: first those that do not work, then
 * those out of date, then those on a node with many copies.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param t      the copy
 * @return       the rating; higher goes first
 */
static size_t expendable(const at_view *v, const char *owner, const at_service *s, const at_view_task *t) {
    size_t rating = copies_on(v, owner, s, t->info.node);
    if (!is_running(t) || t->info.status.health == AT_HEALTH_BAD) {
        rating += 1000000;
    }
    if (!at_plan_is_current(t, s)) {
        rating += 100000;
    }
    return rating;
}

/**
 * Decides what to do about a service. An update replaces one copy at a time,
 * and only while all copies run well, so that a bad one costs only one copy.
 * A copy that is stopping keeps its place until it has ended, so that there
 * are never more copies than wanted.
 *
 * A copy that fails its health check is replaced, one at a time too: if all of
 * them fail, the cause may be elsewhere.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param now    the time
 * @return       what to do
 */
at_plan at_plan_service(const at_view *v, const char *owner, const at_service *s, uint64_t now) {
    at_plan       plan  = { 0, NULL, NULL };
    at_view_task *worst = NULL, *old = NULL;
    size_t        copies = 0, stopping = 0, held = 0, highest = 0;
    int           all_well = 1;
    for (size_t i = 0; i < v->ntasks; i++) {
        at_view_task *t = v->tasks[i];

        /* A copy lost with its node that holds its place counts, but there
         * is nothing to do about it. */
        if (is_of(t, owner, s) && at_plan_holds(v, t, s)) {
            held++;
            continue;
        }
        if (!is_copy(t, owner, s)) {
            continue;
        }

        if (t->stopping) {
            stopping++;
            continue;
        }
        copies++;
        all_well = all_well && is_well(v, t, now);

        /* Find the first to go, and one to replace: an idle one, if any. */
        size_t rating = expendable(v, owner, s, t);
        if (rating > highest) {
            worst   = t;
            highest = rating;
        }
        if (!at_plan_is_current(t, s) && (!old || is_useless(v, t))) {
            old = t;
        }
        if (at_plan_is_current(t, s) && is_useless(v, t) && is_running(t)) {
            plan.sick = t;
        }
    }

    /* Sick copies are replaced one at a time. */
    if (stopping) {
        plan.sick = NULL;
    }

    if (copies + stopping + held < s->count) {
        plan.start = 1;
    } else if (copies > s->count) {
        plan.stop = worst;
    } else if (copies == s->count && old && (all_well || is_useless(v, old))) {
        plan.stop = old;
    }
    return plan;
}

/**
 * Checks whether a node can have another copy of a service.
 * @param n       the node
 * @param s       the service
 * @param state   what we remember about it
 * @param copies  how many copies the node has
 * @return        nonzero if it can
 */
static int has_place(const at_view_node *n, const at_service *s, const at_service_state *state, size_t copies) {
    for (size_t i = 0; i < state->navoid; i++) {
        if (strcmp(state->avoid[i], n->info.id) == 0) {
            return 0;
        }
    }

    /* Two copies cannot have the same port of the same node. */
    return at_view_fits(n, &s->task) && (copies == 0 || s->task.nports == 0);
}

/**
 * Chooses a node for another copy of a service: the one with the fewest copies,
 * and of those the one with the most free memory.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param state  what we remember about it
 * @return       the node's ID, or NULL if there is no place now
 */
const char *at_plan_node(const at_view *v, const char *owner, const at_service *s, const at_service_state *state) {
    const char *best   = NULL;
    size_t      fewest = 0;
    uint64_t    most   = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        const at_view_node *n      = v->nodes[i];
        size_t              copies = copies_on(v, owner, s, n->info.id);
        if (!has_place(n, s, state, copies)) {
            continue;
        }

        uint64_t memory = n->info.total.memory - n->info.used.memory;
        if (!best || copies < fewest || (copies == fewest && memory > most)) {
            best   = n->info.id;
            fewest = copies;
            most   = memory;
        }
    }
    return best;
}

/**
 * Finds a volume that a service needs and no connected node has.
 * @param v  the view
 * @param s  the service
 * @return   the volume's name, or NULL if there is none
 */
static const char *missing_volume(const at_view *v, const at_service *s) {
    for (uint32_t i = 0; i < s->task.nmounts; i++) {
        size_t k = 0;
        while (k < v->nnodes && !at_view_has_volume(v->nodes[k], s->task.mounts[i].volume)) {
            k++;
        }
        if (k == v->nnodes) {
            return s->task.mounts[i].volume;
        }
    }
    return NULL;
}

/**
 * Says why there is no place for another copy of a service.
 * @param v     the view
 * @param s     the service
 * @param out   set to the reason
 * @param size  room in out
 */
void at_plan_why_waiting(const at_view *v, const at_service *s, char *out, size_t size) {
    size_t up = 0, with_volumes = 0, with_room = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        up += v->nodes[i]->info.status == AT_NODE_UP;
        with_volumes += at_view_has_volumes(v->nodes[i], &s->task) != 0;
        with_room += at_view_has_room(v->nodes[i], &s->task) != 0;
    }

    /* The first reason that applies is the one to tell, so the order matters. */
    const char         *volume = missing_volume(v, s);
    const at_resources *r      = &s->task.resources;
    if (!up) {
        snprintf(out, size, "waiting: no node is connected");
        return;
    }
    if (volume) {
        snprintf(out, size, "waiting: no connected node has the volume %s", volume);
        return;
    }

    if (!with_volumes) {
        snprintf(out, size, "waiting: no connected node has all the volumes it needs");
        return;
    }
    if (!with_room) {
        snprintf(out, size, "waiting: no node has room for %.2f CPU and %llu MiB", r->cpu_milli / 1000.0, (unsigned long long)(r->memory >> 20));
        return;
    }

    if (s->task.nports) {
        snprintf(out, size, "waiting: its ports are taken on every node that has room");
        return;
    }
    snprintf(out, size, "waiting: the supervisor has not found it a place yet");
}

/**
 * Notes that a current copy of a service has ended by itself, or fails its
 * health check. If it did not work for long, the next one has to wait, twice
 * as long every time.
 * @param state  what we remember about the service
 * @param t      the copy
 * @param now    the time
 */
void at_plan_ended(at_service_state *state, const at_view_task *t, uint64_t now) {
    uint64_t delay = 1000;
    if (t->info.status.state == AT_TASK_LOST) {
        return; /* not the service's fault */
    }

    int sick = t->info.status.health == AT_HEALTH_BAD;
    if (has_settled(t, now) && (!sick || now - t->running_since >= AT_LONG_MS)) {
        state->failures = 0;
    } else {
        state->failures++;
        delay = state->failures > 6 ? AT_MAX_BACKOFF_MS : 1000ull << (state->failures - 1);
    }
    state->next_start = now + delay;
}
