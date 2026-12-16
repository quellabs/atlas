/* The cluster as seen by someone who watches it: the nodes, tasks and managers
 * that the master told us about. */
#ifndef ATLAS_VIEW_H
#define ATLAS_VIEW_H

#include "atlas/msg.h"

typedef struct {
    at_arena     arena;
    at_node_info info;
} at_view_node;

typedef struct {
    at_arena     arena;
    at_task_info info;
    /* For the supervisor's own use; kept when the task changes. */
    uint64_t running_since; /* when we first saw it running, or 0 */
    int      stopping;      /* it has to stop: we asked for that, or the master says so */
    int      outdated;      /* it is to be replaced, though its service has not changed */
    int      ended_before;  /* it had ended when we began to pay attention */
} at_view_task;

/* A manager that the cluster knows. */
typedef struct {
    char id[AT_ID_MAX + 1];
    int  status; /* an at_manager_state */
} at_view_manager;

/* Zero-initialize. */
typedef struct {
    at_view_node   **nodes;
    at_view_task   **tasks;
    at_view_manager *managers;
    size_t           nnodes, ntasks, nmanagers;
} at_view;

at_view_node *at_view_got_node(at_view *v, const at_frame *f);
at_view_task *at_view_got_task(at_view *v, const at_frame *f);
int           at_view_got_manager(at_view *v, const at_frame *f);

at_view_node *at_view_find_node(const at_view *v, const char *id);
at_view_task *at_view_find_task(const at_view *v, const char *owner, const char *id);

int         at_view_has_volume(const at_view_node *n, const char *name);
int         at_view_has_volumes(const at_view_node *n, const at_task *t);
const char *at_view_missing_volume(const at_view *v, const at_task *t);
int         at_view_has_room(const at_view_node *n, const at_task *t);
int         at_view_fits(const at_view_node *n, const at_task *t);

/* Room for the name of a port, such as 53/udp. */
#define AT_PORT_NAME 12
void at_view_port_name(const at_taken_port *p, char out[AT_PORT_NAME]);

void at_view_remove_task(at_view *v, at_view_task *t);
void at_view_clear(at_view *v);

#endif
