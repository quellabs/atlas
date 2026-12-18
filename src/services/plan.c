#include "services/plan.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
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
 *
 * A service that is short of copies, because there is no place for more, is
 * still updated: an old copy is offered for its place, one at a time.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param now    the time
 * @return       what to do
 */
at_plan at_plan_service(const at_view *v, const char *owner, const at_service *s, uint64_t now) {
    at_plan       plan  = { 0, NULL, NULL, NULL };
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
        plan.old   = !stopping && old && (all_well || is_useless(v, old)) ? old : NULL;
    } else if (copies > s->count) {
        plan.stop = worst;
    } else if (copies == s->count && old && (all_well || is_useless(v, old))) {
        plan.stop = old;
    }
    return plan;
}

/**
 * Counts the copies of a service on each node of a view, also those that are
 * stopping.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @return       the counts, in the order of v->nodes, to be freed
 */
static size_t *count_copies(const at_view *v, const char *owner, const at_service *s) {
    size_t *on = at_xcalloc(v->nnodes + 1, sizeof *on);
    for (size_t i = 0; i < v->ntasks; i++) {
        if (!is_copy(v->tasks[i], owner, s)) {
            continue;
        }

        /* The node it is on, if the view has it. */
        for (size_t k = 0; k < v->nnodes; k++) {
            if (strcmp(v->nodes[k]->info.id, v->tasks[i]->info.node) == 0) {
                on[k]++;
                break;
            }
        }
    }
    return on;
}

/**
 * Counts the copies of a service on the nodes that have one value of a field.
 * @param v      the view
 * @param on     the copies on each node, from count_copies
 * @param field  the field
 * @param value  its value
 * @return       the number of copies
 */
static size_t copies_per_value(const at_view *v, const size_t *on, const char *field, const char *value) {
    size_t n = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        const char *other = at_constraint_value(&v->nodes[i]->info, field);
        n += other && strcmp(other, value) == 0 ? on[i] : 0;
    }
    return n;
}

/**
 * Finds a constraint that counts copies, UNIQUE or MAX_PER, that a node fails:
 * the value it has of the field has as many copies as the constraint allows.
 * @param v   the view
 * @param on  the copies on each node, from count_copies
 * @param s   the service
 * @param n   the node, which passes the constraints by its values
 * @return    the constraint, or NULL if there is none
 */
static const at_constraint *full(const at_view *v, const size_t *on, const at_service *s, const at_view_node *n) {
    for (uint32_t i = 0; i < s->nconstraints; i++) {
        const at_constraint *c = &s->constraints[i];
        if (!c->max) {
            continue;
        }
        if (copies_per_value(v, on, c->field, at_constraint_value(&n->info, c->field)) >= c->max) {
            return c;
        }
    }
    return NULL;
}

/**
 * Counts how many copies there are on the values of a node that GROUP_BY
 * spreads the copies over. The lowest goes first.
 * @param v   the view
 * @param on  the copies on each node, from count_copies
 * @param s   the service
 * @param n   the node, which passes the constraints by its values
 * @return    the number of copies
 */
static size_t grouped(const at_view *v, const size_t *on, const at_service *s, const at_view_node *n) {
    size_t copies = 0;
    for (uint32_t i = 0; i < s->nconstraints; i++) {
        const at_constraint *c = &s->constraints[i];
        if (c->op == AT_GROUP_BY) {
            copies += copies_per_value(v, on, c->field, at_constraint_value(&n->info, c->field));
        }
    }
    return copies;
}

/**
 * Checks whether a node can have another copy of a service.
 * @param v      the view
 * @param on     the copies on each node, from count_copies
 * @param k      the node's place in the view
 * @param s      the service
 * @param state  what we remember about it
 * @return       nonzero if it can
 */
static int has_place(const at_view *v, const size_t *on, size_t k, const at_service *s, const at_service_state *state) {
    const at_view_node *n = v->nodes[k];
    if (!at_services_allows(s, &n->info) || full(v, on, s, n)) {
        return 0;
    }
    for (size_t i = 0; i < state->navoid; i++) {
        if (strcmp(state->avoid[i], n->info.id) == 0) {
            return 0;
        }
    }

    /* Two copies cannot have the same port of the same node. */
    return at_view_fits(n, &s->task) && (on[k] == 0 || s->task.nports == 0);
}

/**
 * Chooses a node for another copy of a service: of those with a place, one on
 * the values with the fewest copies, for GROUP_BY; of those, one with the
 * fewest copies; and of those, the one with the most free memory.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param state  what we remember about it
 * @return       the node's ID, or NULL if there is no place now
 */
const char *at_plan_node(const at_view *v, const char *owner, const at_service *s, const at_service_state *state) {
    size_t     *on    = count_copies(v, owner, s);
    const char *best  = NULL;
    size_t      least = 0, fewest = 0;
    uint64_t    most = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        const at_view_node *n = v->nodes[i];
        if (!has_place(v, on, i, s, state)) {
            continue;
        }

        size_t   group  = grouped(v, on, s, n);
        uint64_t memory = n->info.total.memory - n->info.used.memory;
        if (!best || group < least || (group == least && (on[i] < fewest || (on[i] == fewest && memory > most)))) {
            best   = n->info.id;
            least  = group;
            fewest = on[i];
            most   = memory;
        }
    }

    free(on);
    return best;
}

/* How the reasons to wait are said: of every node, or of the nodes that pass
 * a service's constraints. */
typedef struct {
    const char *none_up, *volume, *volumes, *room, *ports;
} wording;

static const wording of_all = {
    "no node is connected",
    "no connected node has the volume %s",
    "no connected node has all the volumes it needs",
    "no node has room for %.2f CPU and %llu MiB",
    "its ports are taken on every node that has room",
};

static const wording of_its_own = {
    "no node that passes its constraints is connected",
    "no node that passes its constraints has the volume %s",
    "no node that passes its constraints has all the volumes it needs",
    "no node that passes its constraints has room for %.2f CPU and %llu MiB",
    "its ports are taken on every node that passes its constraints and has room",
};

/**
 * Says the first reason that applies why the nodes of a view are not up, or
 * have no room for another copy of a service; the order matters.
 * @param v     the nodes to consider
 * @param s     the service
 * @param w     how to say it
 * @param out   set to the reason
 * @param size  room in out
 * @return      nonzero if there is such a reason
 */
static int say_why(const at_view *v, const at_service *s, const wording *w, char *out, size_t size) {
    size_t up = 0, with_volumes = 0, with_room = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        up += v->nodes[i]->info.status == AT_NODE_UP;
        with_volumes += at_view_has_volumes(v->nodes[i], &s->task) != 0;
        with_room += at_view_has_room(v->nodes[i], &s->task) != 0;
    }

    const char         *volume = at_view_missing_volume(v, &s->task);
    const at_resources *r      = &s->task.resources;
    if (!up) {
        snprintf(out, size, "waiting: %s", w->none_up);
        return 1;
    }

    if (volume) {
        snprintf(out, size, "waiting: ");
        snprintf(out + strlen(out), size - strlen(out), w->volume, volume);
        return 1;
    }
    if (!with_volumes) {
        snprintf(out, size, "waiting: %s", w->volumes);
        return 1;
    }

    if (!with_room) {
        snprintf(out, size, "waiting: ");
        snprintf(out + strlen(out), size - strlen(out), w->room, r->cpu_milli / 1000.0, (unsigned long long)(r->memory >> 20));
        return 1;
    }
    return 0;
}

/**
 * Finds a constraint of a service that no node of the cluster passes alone,
 * by its values.
 * @param v  the view
 * @param s  the service
 * @return   the constraint, or NULL if each is passed by some node
 */
const at_constraint *at_plan_unmatched(const at_view *v, const at_service *s) {
    for (uint32_t i = 0; i < s->nconstraints; i++) {
        size_t k = 0;
        while (k < v->nnodes && (v->nodes[k]->info.status == AT_NODE_REMOVED || !at_constraint_admits(&s->constraints[i], &v->nodes[k]->info))) {
            k++;
        }
        if (k == v->nnodes) {
            return &s->constraints[i];
        }
    }
    return NULL;
}

/**
 * Says that no node passes a service's constraints: the first one that no
 * node in the cluster passes alone, or that they do not all fit together.
 * @param v     the view
 * @param s     the service
 * @param out   set to the reason
 * @param size  room in out
 */
static void say_no_match(const at_view *v, const at_service *s, char *out, size_t size) {
    const at_constraint *c = at_plan_unmatched(v, s);
    char                 what[2 * AT_REGEXP_MAX_PATTERN];
    if (!c) {
        snprintf(out, size, "waiting: no node passes all its constraints together");
        return;
    }
    at_constraint_describe(c, what, sizeof what);
    snprintf(out, size, "waiting: no node passes %s", what);
}

/**
 * Says that every node with room is full by a constraint that counts copies,
 * UNIQUE or MAX_PER, if there is one that they all fail.
 * @param v     the view
 * @param on    the copies on each of its nodes, from count_copies
 * @param own   the nodes that pass the constraints by their values
 * @param s     the service
 * @param out   set to the reason
 * @param size  room in out
 * @return      nonzero if there is such a constraint
 */
static int say_full(const at_view *v, const size_t *on, const at_view *own, const at_service *s, char *out, size_t size) {
    /* The one constraint that each node with room fails, if they fail one. */
    const at_constraint *first = NULL;
    for (size_t i = 0; i < own->nnodes; i++) {
        if (!at_view_has_room(own->nodes[i], &s->task)) {
            continue;
        }

        const at_constraint *c = full(v, on, s, own->nodes[i]);
        if (!c || (first && c != first)) {
            return 0;
        }
        first = c;
    }

    if (!first) {
        return 0;
    }

    if (first->op == AT_UNIQUE) {
        snprintf(out, size, "waiting: every value of %s has a copy (UNIQUE)", first->field);
        return 1;
    }
    snprintf(out, size, "waiting: every value of %s has %u copies (MAX_PER)", first->field, (unsigned)first->max);
    return 1;
}

/**
 * Says why the nodes that pass a service's constraints have no place for
 * another copy; the order matters.
 * @param v     the view
 * @param on    the copies on each of its nodes, from count_copies
 * @param own   the nodes that pass the constraints by their values
 * @param s     the service
 * @param out   set to the reason
 * @param size  room in out
 */
static void say_waiting(const at_view *v, const size_t *on, const at_view *own, const at_service *s, char *out, size_t size) {
    const wording *w = s->nconstraints ? &of_its_own : &of_all;
    if (say_why(own, s, w, out, size) || say_full(v, on, own, s, out, size)) {
        return;
    }
    if (s->task.nports) {
        snprintf(out, size, "waiting: %s", w->ports);
        return;
    }
    snprintf(out, size, "waiting: the supervisor has not found it a place yet");
}

/**
 * Says why there is no place for another copy of a service. One with
 * constraints is only told about the nodes that pass them.
 * @param v      the view
 * @param owner  the supervisor that runs the service
 * @param s      the service
 * @param out    set to the reason
 * @param size   room in out
 */
void at_plan_why_waiting(const at_view *v, const char *owner, const at_service *s, char *out, size_t size) {
    at_view own = { 0 };
    own.nodes   = at_xcalloc(v->nnodes + 1, sizeof *own.nodes);
    for (size_t i = 0; i < v->nnodes; i++) {
        if (!at_services_allows(s, &v->nodes[i]->info)) {
            continue;
        }
        own.nodes[own.nnodes++] = v->nodes[i];
    }

    size_t *on = count_copies(v, owner, s);
    if (own.nnodes) {
        say_waiting(v, on, &own, s, out, size);
    } else {
        say_no_match(v, s, out, size);
    }
    free(on);
    free(own.nodes);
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
