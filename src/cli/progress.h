/* Shows how the services are doing, once or until all is well. */
#ifndef ATLAS_PROGRESS_H
#define ATLAS_PROGRESS_H

#include "services/status.h"

#include <stdio.h>

int at_progress_print(const at_view *v, const char *owner, const at_services *s, int supervisor);

/* Warnings about a file of services, that do not stop a deploy. */
size_t at_progress_warn_copies(FILE *out, const at_services *s);
size_t at_progress_warn_nodes(FILE *out, const at_view *v, const at_services *s);

enum at_progress_result {
    AT_PROGRESS_GOING,
    AT_PROGRESS_DONE,
    AT_PROGRESS_STUCK,
};

/* Zero-initialize. */
typedef struct {
    char   **last; /* what was printed about each service */
    int      started, leftovers;
    uint64_t well_since, stuck_since;
} at_progress;

int  at_progress_step(at_progress *p, const at_view *v, const char *owner, const at_services *s, int supervisor, uint64_t now);
void at_progress_free(at_progress *p, const at_services *s);

#endif
