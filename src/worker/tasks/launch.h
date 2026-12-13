/* Starting a task, as the master says: its container is created, the image
 * pulled first if Docker does not have it (see tasks/pull.h), and then the
 * container is started. A task that is stopped meanwhile, or that cannot be
 * started, fails, and its container goes. */
#ifndef ATLAS_LAUNCH_H
#define ATLAS_LAUNCH_H

#include "worker/tasks/tasks.h"

void at_launch_message(const at_frame *f);
void at_launch_create(at_worker_task *t);
void at_launch_fail(at_worker_task *t, const char *message);
void at_launch_fail_docker(at_worker_task *t, int status, const char *body, size_t len);
int  at_launch_stop_wanted(at_worker_task *t);

#endif
