/* Noticing that someone has changed the description of the services on the web
 * page, so that atlas deploy does not undo that by accident. */
#ifndef ATLAS_EDIT_H
#define ATLAS_EDIT_H

#include <stddef.h>
#include <stdio.h>

int at_edit_undone(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len);

#endif
