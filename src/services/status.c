#include "services/status.h"

#include "atlas/state.h"
#include "services/plan.h"

#include <stdio.h>
#include <string.h>

/* What there is of a service. */
typedef struct {
    uint32_t            running, starting, old, kept; /* kept: old ones that run and are not stopping */
    const at_view_task *ended;                        /* the last copy, if it ended by itself or was not healthy */
    uint32_t            unchecked;                    /* of those starting, how many wait for their health check */
    const char         *away;                         /* a disconnected node with a copy */
    const char         *unverified;                   /* an unverified node with a copy */
    const char         *held;                         /* a lost node that may still run a copy: see at_plan_holds */
} counts;

/**
 * Counts a copy of a service that has not ended, by what it is doing.
 * @param c        the counts
 * @param t        the copy
 * @param current  nonzero if it is made from the current description
 */
static void count_copy(counts *c, const at_view_task *t, int current) {
    uint8_t state = t->info.status.state;
    int     sick  = t->info.status.health == AT_HEALTH_BAD;
    if (current && sick) {
        c->ended = t;
    }

    /* Old copies, and those being stopped, are on their way out. */
    if (!current || t->stopping) {
        c->old++;
        c->kept += state == AT_TASK_RUNNING && !t->stopping;
        return;
    }

    /* One that runs but has not passed its health check is starting, unless
     * it fails it. */
    if (state == AT_TASK_RUNNING && !at_plan_is_healthy(t)) {
        c->starting += !sick;
        c->unchecked += !sick;
        return;
    }

    if (state == AT_TASK_RUNNING) {
        c->running++;
        c->ended = NULL; /* that has been made good */
        return;
    }
    c->starting++;
}

/**
 * Counts one task of a service. Tasks come in the order in which they were
 * claimed.
 * @param c  the counts
 * @param v  the view
 * @param t  the task
 * @param s  the service
 */
static void count(counts *c, const at_view *v, const at_view_task *t, const at_service *s) {
    uint8_t             state   = t->info.status.state;
    int                 sick    = t->info.status.health == AT_HEALTH_BAD;
    int                 current = at_plan_is_current(t, s);
    const at_view_node *n       = at_view_find_node(v, t->info.node);
    if (at_plan_holds(v, t, s)) {
        c->held = t->info.node;
        return;
    }

    /* A copy that has ended tells why the service fails only if it is
     * current, ended by itself or failed its health check, and ended while
     * we were watching. */
    if (at_task_final(state)) {
        if (current && state != AT_TASK_LOST && (!t->stopping || sick) && !t->ended_before) {
            c->ended = t;
        }
        return;
    }

    /* An unverified node stays so until a person trusts it; one that is
     * away comes back, or is declared lost and its copies replaced. */
    if (n && n->info.status == AT_NODE_UNVERIFIED) {
        c->unverified = t->info.node;
    } else if (!n || n->info.status != AT_NODE_UP) {
        c->away = t->info.node;
    }
    count_copy(c, t, current);
}

/**
 * Describes how the last copy of a service failed.
 * @param t    the copy
 * @param out  set to the status
 */
static void describe_end(const at_task_status *t, at_status *out) {
    out->kind = AT_STATUS_STUCK;
    if (t->health == AT_HEALTH_BAD) {
        snprintf(out->text, sizeof out->text, "failing: the last copy failed its health check; see atlas logs");
    } else if (t->state == AT_TASK_EXITED) {
        snprintf(out->text, sizeof out->text, "failing: the last copy ended with exit code %d; see atlas logs", (int)t->exit_code);
    } else {
        snprintf(out->text, sizeof out->text, "failing: %s", t->message);
    }
}

/**
 * Sets a status.
 * @param out   the status
 * @param kind  an at_status_kind
 * @param text  the same in words
 */
static void set(at_status *out, int kind, const char *text) {
    out->kind = kind;
    snprintf(out->text, sizeof out->text, "%s", text);
}

/**
 * Sets the status of a service from its counts.
 * @param c           the counts
 * @param v           the view
 * @param owner       the supervisor that runs the service
 * @param s           the service
 * @param supervisor  nonzero if its supervisor is connected
 * @param out         set to the status
 */
static void describe(const counts *c, const at_view *v, const char *owner, const at_service *s, int supervisor, at_status *out) {
    /* The first that applies is the status, so the order matters. Trouble
     * with nodes comes first. */
    if (c->unverified) {
        out->kind = AT_STATUS_STUCK;
        snprintf(out->text, sizeof out->text, "node %s is unverified: atlas nodes trust %s", c->unverified, c->unverified);
        return;
    }
    if (c->away) {
        out->kind = AT_STATUS_BUSY;
        snprintf(out->text, sizeof out->text, "node %s is not connected", c->away);
        return;
    }

    if (c->held) {
        out->kind = AT_STATUS_STUCK;
        snprintf(out->text, sizeof out->text, "waiting: node %s is lost, and may still run a copy; once it is gone for good: atlas remove node %s", c->held, c->held);
        return;
    }
    if (c->running == s->count && !c->starting && !c->old) {
        set(out, AT_STATUS_WELL, s->count ? "running" : "switched off");
        return;
    }

    /* Without its supervisor, nothing will change. */
    if (!supervisor) {
        set(out, AT_STATUS_STUCK, "waiting: the supervisor is not connected");
        return;
    }
    if (c->ended && c->running < s->count) {
        describe_end(&c->ended->info.status, out);
        return;
    }

    if (c->starting) {
        set(out, AT_STATUS_BUSY, c->unchecked == c->starting ? "starting: waiting for its health check" : "starting");
        return;
    }
    if (c->old) {
        set(out, AT_STATUS_BUSY, "updating");
        return;
    }

    if (c->running > s->count) {
        set(out, AT_STATUS_BUSY, "stopping copies");
        return;
    }
    out->kind = AT_STATUS_STUCK;
    at_plan_why_waiting(v, owner, s, out->text, sizeof out->text);
}

/**
 * Tells how a service is doing.
 * @param v          the view, including tasks that have ended
 * @param owner      the supervisor that runs the service
 * @param s          the service
 * @param supervisor  nonzero if that supervisor is connected
 * @param out        set to the status
 */
void at_status_of(const at_view *v, const char *owner, const at_service *s, int supervisor, at_status *out) {
    counts c = { 0 };
    for (size_t i = 0; i < v->ntasks; i++) {
        const at_view_task *t = v->tasks[i];
        if (strcmp(t->info.status.task.owner, owner) != 0 || strcmp(t->info.group, s->task.group) != 0) {
            continue;
        }
        count(&c, v, t, s);
    }

    out->running = c.running;
    describe(&c, v, owner, s, supervisor, out);

    /* What still runs of the old version is worth knowing while stuck. */
    if (out->kind == AT_STATUS_STUCK && c.kept) {
        size_t n = strlen(out->text);
        snprintf(out->text + n, sizeof out->text - n, " (still running the old version: %u)", (unsigned)c.kept);
    }
}

/**
 * Checks whether something still runs of services that are no longer wanted.
 * @param v      the view
 * @param owner  the supervisor that runs the services
 * @param s      the services that are wanted
 * @return       nonzero if so
 */
int at_status_leftovers(const at_view *v, const char *owner, const at_services *s) {
    for (size_t i = 0; i < v->ntasks; i++) {
        const at_task_info *t = &v->tasks[i]->info;
        if (!at_task_final(t->status.state) && strcmp(t->status.task.owner, owner) == 0 && !at_services_find(s, t->group)) {
            return 1;
        }
    }
    return 0;
}
