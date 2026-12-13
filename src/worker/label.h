/* What a container's task is, kept in a label of the container, with the proof that a master of
 * the cluster gave it to this node. A master that has lost everything can learn from it again what
 * runs, and take it over: see docs/recovery.md.
 *
 * Programs that watch containers may copy labels to elsewhere, so it has nothing in it that can
 * contain a password: not the arguments, the environment or the health check. */
#ifndef ATLAS_LABEL_H
#define ATLAS_LABEL_H

#include "atlas/msg.h"

char *at_label_write(const at_task_proof *p);
int   at_label_read(const char *text, const char *owner, const char *id, at_buf *out);

#endif
