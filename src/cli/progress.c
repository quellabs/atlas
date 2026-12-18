#include "cli/progress.h"

#include "core/util.h"
#include "services/plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WELL_MS  5000  /* how long all must be well; the supervisor trusts a copy after as long */
#define STUCK_MS 10000 /* how long something must be stuck */

/**
 * Prints a table of the services.
 * @param v          the view
 * @param owner      their supervisor
 * @param s          the services
 * @param supervisor  nonzero if that is connected
 * @return           nonzero if all is well
 */
int at_progress_print(const at_view *v, const char *owner, const at_services *s, int supervisor) {
    int well = supervisor;
    printf("%-20s %-10s %s\n", "SERVICE", "RUNNING", "STATUS");

    for (size_t i = 0; i < s->n; i++) {
        at_status status;
        char      running[32];
        at_status_of(v, owner, &s->items[i], supervisor, &status);
        snprintf(running, sizeof running, "%u of %u", (unsigned)status.running, (unsigned)s->items[i].count);
        printf("%-20s %-10s %s\n", s->items[i].task.group, running, status.text);
        well = well && status.kind == AT_STATUS_WELL;
    }

    if (at_status_leftovers(v, owner, s)) {
        printf("Services that were removed are still being stopped.\n");
        well = 0;
    }
    if (!supervisor) {
        printf("The supervisor is not connected, so nothing is started or replaced. Start it: atlas supervisor\n");
    }
    return well;
}

/**
 * Warns about a constraint of a service that no node of the cluster passes.
 * @param out  where to
 * @param v    the view of the cluster
 * @param s    the service
 * @return     nonzero if there is one
 */
static int warn_no_match(FILE *out, const at_view *v, const at_service *s) {
    const at_constraint *c = at_plan_unmatched(v, s);
    char                 what[2 * AT_REGEXP_MAX_PATTERN];
    if (!c) {
        return 0;
    }
    at_constraint_describe(c, what, sizeof what);
    fprintf(out, "warning: %s cannot run: no node passes %s; one may be added later\n", s->task.group, what);
    return 1;
}

/**
 * Counts the values of a field among the nodes that a service may run on.
 * @param v      the view of the cluster
 * @param s      the service
 * @param field  the field
 * @return       how many different values there are
 */
static size_t count_values(const at_view *v, const at_service *s, const char *field) {
    size_t n = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        const char *value = at_constraint_value(&v->nodes[i]->info, field);
        if (v->nodes[i]->info.status == AT_NODE_REMOVED || !at_services_allows(s, &v->nodes[i]->info)) {
            continue;
        }

        /* Counted at the first node that has it. */
        size_t k = 0;
        while (k < i && (v->nodes[k]->info.status == AT_NODE_REMOVED || !at_services_allows(s, &v->nodes[k]->info) || strcmp(at_constraint_value(&v->nodes[k]->info, field), value) != 0)) {
            k++;
        }
        n += k == i;
    }
    return n;
}

/**
 * Warns about copies of a service that can never all run on the nodes that
 * the cluster has now: more than UNIQUE or MAX_PER allow over the values
 * there are, or more copies with ports than nodes.
 * @param out  where to
 * @param v    the view of the cluster
 * @param s    the service
 * @return     how many warnings
 */
static size_t warn_too_many(FILE *out, const at_view *v, const at_service *s) {
    size_t n = 0, nodes = count_values(v, s, "node");
    if (!nodes) {
        return 0; /* no workers yet, which says nothing */
    }

    for (uint32_t i = 0; i < s->nconstraints; i++) {
        const at_constraint *c      = &s->constraints[i];
        size_t               values = count_values(v, s, c->field);
        if (!c->max || s->count <= values * c->max) {
            continue;
        }
        fprintf(out, "warning: %s has %u copies, but %s %s allows %zu on the %zu values of %s that its nodes have now\n", s->task.group, (unsigned)s->count, c->field, at_constraint_op_name(c->op), values * c->max, values, c->field);
        n++;
    }

    /* Two copies with ports cannot share a node. Without constraints, any
     * node that is added later will do. */
    if (s->nconstraints && s->task.nports && s->count > nodes) {
        fprintf(out, "warning: %s has ports and %u copies, but only %zu nodes that it may run on: two copies with ports cannot share a node\n", s->task.group, (unsigned)s->count, nodes);
        n++;
    }
    return n;
}

/**
 * Warns about services whose copies the nodes of the cluster cannot all run,
 * as far as their constraints and ports tell. Nodes may be added later, so
 * this does not stop a deploy.
 * @param out  where to
 * @param v    the view of the cluster
 * @param s    the services
 * @return     how many warnings
 */
size_t at_progress_warn(FILE *out, const at_view *v, const at_services *s) {
    size_t n = 0;
    for (size_t i = 0; i < s->n; i++) {
        const at_service *x = &s->items[i];
        if (!x->count) {
            continue;
        }
        n += warn_no_match(out, v, x) ? 1 : warn_too_many(out, v, x);
    }
    return n;
}

/**
 * Prints how a service is doing, if that has changed.
 * @param last  what was printed before, or NULL; replaced
 * @param s     the service
 * @param st    its status
 */
static void print_change(char **last, const at_service *s, const at_status *st) {
    char line[sizeof st->text + AT_ID_MAX + 64];
    snprintf(line, sizeof line, "%-20s %u of %u  %s", s->task.group, (unsigned)st->running, (unsigned)s->count, st->text);
    if (*last && strcmp(*last, line) == 0) {
        return;
    }

    /* Print it, and remember it for next time. */
    printf("%s\n", line);
    fflush(stdout);
    size_t size = strlen(line) + 1;
    *last       = at_xrealloc(*last, size);
    memcpy(*last, line, size);
}

/**
 * Checks whether something has been so for long enough.
 * @param since  when it began, or 0; updated
 * @param is_so  nonzero if it is so now
 * @param ms     how long
 * @param now    the time, not 0
 * @return       nonzero if it has
 */
static int lasts(uint64_t *since, int is_so, uint64_t ms, uint64_t now) {
    if (!is_so) {
        *since = 0;
    } else if (!*since) {
        *since = now;
    }
    return is_so && now - *since >= ms;
}

/**
 * Follows the services after they were deployed. Call it regularly.
 * @param p          what we remember
 * @param v          the view
 * @param owner      their supervisor
 * @param s          the services
 * @param supervisor  nonzero if that is connected
 * @param now        the time, in milliseconds
 * @return           an at_progress_result
 */
int at_progress_step(at_progress *p, const at_view *v, const char *owner, const at_services *s, int supervisor, uint64_t now) {
    if (!p->last) {
        p->last = at_xcalloc(s->n + 1, sizeof *p->last);
    }

    int well = !at_status_leftovers(v, owner, s), stuck = 0;
    if (!well && !p->leftovers) {
        p->leftovers = 1;
        printf("stopping services that were removed\n");
    }

    for (size_t i = 0; i < s->n; i++) {
        at_status st;
        at_status_of(v, owner, &s->items[i], supervisor, &st);
        print_change(&p->last[i], &s->items[i], &st);
        well  = well && st.kind == AT_STATUS_WELL;
        stuck = stuck || st.kind == AT_STATUS_STUCK;
    }

    /* If nothing had to change, there is nothing to wait for. */
    int first  = !p->started;
    p->started = 1;
    if (lasts(&p->well_since, well, first ? 0 : WELL_MS, now)) {
        return AT_PROGRESS_DONE;
    }
    return lasts(&p->stuck_since, stuck || (!supervisor && !well), STUCK_MS, now) ? AT_PROGRESS_STUCK : AT_PROGRESS_GOING;
}

/**
 * Frees what was remembered.
 * @param p  it
 * @param s  the services
 */
void at_progress_free(at_progress *p, const at_services *s) {
    for (size_t i = 0; p->last && i < s->n; i++) {
        free(p->last[i]);
    }
    free(p->last);
    memset(p, 0, sizeof *p);
}
