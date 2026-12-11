/* What a container's task is, kept in a label of the container. A master that has lost everything
 * can learn from it again what runs.
 *
 * Programs that watch containers may copy labels to elsewhere, so it has nothing in it that can
 * contain a password: not the arguments, the environment or the health check. */
#ifndef ATLAS_LABEL_H
#define ATLAS_LABEL_H

#include "atlas/msg.h"

char *at_label_write(const char *owner, const at_task *task);
int   at_label_read(const char *text, const char *owner, const char *id, at_buf *out);

#endif
