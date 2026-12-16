/* What atlas deploy checks before it deploys a file over the description of
 * the services: that it does not undo what someone changed on the web page,
 * and that it does not remove services by accident. */
#ifndef ATLAS_EDIT_H
#define ATLAS_EDIT_H

#include <stddef.h>
#include <stdio.h>

int at_edit_undone(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len);
int at_edit_removed(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len);

#endif
