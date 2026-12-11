/* Changing the description of the services, as the web page does, and noticing
 * that someone has done so. */
#ifndef ATLAS_EDIT_H
#define ATLAS_EDIT_H

#include <stddef.h>
#include <stdio.h>
#include <time.h>

struct yyjson_val;

char *at_edit_service(const char *text, size_t len, const char *name, const struct yyjson_val *service, time_t now, size_t *out_len, char *error, size_t size);

int at_edit_undone(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len);

#endif
