/* Which cluster the commands work on. "atlas connect" remembers where the
 * masters of a cluster are, and makes it the current one; the other commands
 * use the current cluster, unless --master or ATLAS_MASTER names masters. */
#ifndef ATLAS_CONNECT_H
#define ATLAS_CONNECT_H

#include "cli/settings.h"

#include <stddef.h>

int                at_connect_command(int argc, char **argv);
void               at_connect_add_masters(const char *list);
void               at_connect_set_tls(const char *dir);
void               at_connect_choose(void);
const char *const *at_connect_masters(size_t *n);
const char        *at_connect_tls_dir(void);
const at_settings *at_connect_settings(void);
char              *at_connect_instance_file(void);
const char        *at_connect_leave_how(void);
void               at_connect_free(void);

#endif
