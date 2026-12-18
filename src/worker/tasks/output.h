/* The output of tasks, which the master asks for on behalf of someone: the
 * container system keeps it with the container, also for a while after the
 * task has ended. */
#ifndef ATLAS_OUTPUT_H
#define ATLAS_OUTPUT_H

#include "atlas/msg.h"

void at_output_message(const at_frame *f);

#endif
