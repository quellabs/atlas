/* Stopping a task, and forgetting one that has ended, as the master says. The
 * container of a task that has ended is kept for a while, with its output. */
#ifndef ATLAS_STOP_H
#define ATLAS_STOP_H

#include "worker/tasks/tasks.h"

void at_stop_task(at_worker_task *t);
void at_stop_message(const at_frame *f);

#endif
