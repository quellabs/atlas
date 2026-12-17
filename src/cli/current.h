/* Which cluster the commands work on: the current one that atlas cluster
 * remembers, unless --master or ATLAS_MASTER names masters. Tells the commands
 * where its masters are, and which certificates to use. */
#ifndef ATLAS_CURRENT_H
#define ATLAS_CURRENT_H

#include "cli/settings.h"

#include <stddef.h>

void               at_current_add_masters(const char *list);
void               at_current_set_tls(const char *dir);
void               at_current_choose(void);
const char *const *at_current_masters(size_t *n);
const char        *at_current_tls_dir(void);
const at_settings *at_current_settings(void);
char              *at_current_instance_file(void);
const char        *at_current_leave_how(void);
void               at_current_free(void);

#endif
