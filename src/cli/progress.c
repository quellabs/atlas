#include "cli/progress.h"

#include "core/util.h"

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
        printf("The supervisor is not connected, so nothing is started or replaced. Start it: atlas manager supervisor\n");
    }
    return well;
}

/**
 * Warns about services with ports that have more copies than nodes to run
 * on. Two copies with ports cannot be on one node, so the rest never run.
 * @param out  where to
 * @param s    the services
 * @return     how many warnings
 */
size_t at_progress_warn_copies(FILE *out, const at_services *s) {
    size_t n = 0;
    for (size_t i = 0; i < s->n; i++) {
        const at_service *x = &s->items[i];
        if (!x->task.nports || !x->nnodes || x->count <= x->nnodes) {
            continue;
        }
        fprintf(out, "warning: %s has ports, %u copies and %u nodes, so %u of its copies can never run: two copies with ports cannot share a node\n", x->task.group, (unsigned)x->count, (unsigned)x->nnodes, (unsigned)(x->count - x->nnodes));
        n++;
    }
    return n;
}

/**
 * Warns about nodes that services list, but that the cluster does not know.
 * @param out  where to
 * @param v    the view of the cluster
 * @param s    the services
 * @return     how many warnings
 */
size_t at_progress_warn_nodes(FILE *out, const at_view *v, const at_services *s) {
    size_t n = 0;

    for (size_t i = 0; i < s->n; i++) {
        const at_service *x = &s->items[i];
        for (uint32_t k = 0; k < x->nnodes; k++) {
            if (at_view_find_node(v, x->nodes[k])) {
                continue;
            }
            fprintf(out, "warning: %s lists the node %s, which the cluster does not know; it may be added later\n", x->task.group, x->nodes[k]);
            n++;
        }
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
