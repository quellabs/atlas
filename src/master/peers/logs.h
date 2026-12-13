/* The output of tasks. Whoever asks for it is passed on to the task's worker,
 * and what that sends back is passed on to them. */
#ifndef ATLAS_LOGS_H
#define ATLAS_LOGS_H

#include "master/peers/peers.h"

int at_logs_ask(at_link *l, const at_frame *f, at_arena *arena);
int at_logs_pass(const char *node, const at_frame *f, at_arena *arena);

#endif
