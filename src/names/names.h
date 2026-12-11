/* The names of services, as they follow from what runs in the cluster:
 * SERVICE.MANAGER.atlas. Without the network. */
#ifndef ATLAS_NAMES_NAMES_H
#define ATLAS_NAMES_NAMES_H

#include "core/view.h"
#include "names/dns.h"

/* Zero-initialize. */
typedef struct {
    at_view view; /* the nodes, and the tasks that have not ended */
    char  **seen; /* every name that there was a task for, also if it has ended */
    size_t  nseen;
} at_names;

int  at_names_got_node(at_names *names, const at_frame *f);
int  at_names_got_task(at_names *names, const at_frame *f);
void at_names_clear(at_names *names);

int    at_names_ours(const char *name);
int    at_names_known(const at_names *names, const char *name);
size_t at_names_find(const at_names *names, const char *name, at_ipv4 *out, size_t max);
int    at_names_has_node(const at_names *names, const uint8_t ip[4]);

#endif
