/* Decides what to do about a service, given what runs now. No I/O and no
 * clock, so that it can be tested. */
#ifndef ATLAS_PLAN_H
#define ATLAS_PLAN_H

#include "core/view.h"
#include "services/spec.h"

#define AT_SETTLE_MS      5000   /* a copy that ran this long started well */
#define AT_MAX_BACKOFF_MS 60000  /* between attempts to start what keeps failing */
#define AT_LONG_MS        600000 /* a copy that worked this long had no trouble starting */
#define AT_AVOID_MS       10000  /* how long to stay off a node that had no place */

/* What we remember about a service. */
typedef struct {
    uint32_t failures;                /* copies in a row that failed too soon */
    uint64_t next_start;              /* start none before this time */
    char     (*avoid)[AT_ID_MAX + 1]; /* nodes that had no place */
    size_t   navoid;
    uint64_t avoid_until;
    int      waiting; /* no node has room */
} at_service_state;

/* What to do now. */
typedef struct {
    int           start; /* start a copy */
    at_view_task *stop;  /* a copy to stop, or NULL */
    at_view_task *sick;  /* a copy that fails its health check, to stop if none is missing; or NULL */
    at_view_task *old;   /* a copy out of date, to stop if a missing one has no place; or NULL */
} at_plan;

at_plan     at_plan_service(const at_view *v, const char *owner, const at_service *s, uint64_t now);
const char *at_plan_node(const at_view *v, const char *owner, const at_service *s, const at_service_state *state);

const at_constraint *at_plan_unmatched(const at_view *v, const at_service *s);
void                 at_plan_why_waiting(const at_view *v, const char *owner, const at_service *s, char *out, size_t size);

int  at_plan_is_healthy(const at_view_task *t);
int  at_plan_is_current(const at_view_task *t, const at_service *s);
int  at_plan_holds(const at_view *v, const at_view_task *t, const at_service *s);
void at_plan_ended(at_service_state *state, const at_view_task *t, uint64_t now);

#endif
