/* What every manager that is a part of Atlas does the same: the supervisor, and
 * the one that runs a program of one's own. */
#ifndef ATLAS_MANAGER_COMMON_H
#define ATLAS_MANAGER_COMMON_H

#include "atlas/session.h"

#include <uv.h>

int        at_manager_option(const char *name, const char *value, const char **masters, at_client_options *o, const char **id, const char **tls_dir);
void       at_manager_options(const char *help, at_client_options *o, const char **masters, const char *id);
at_client *at_manager_connect(at_net *net, const at_client_options *o, const at_client_handlers *handlers);
void       at_manager_loop(at_net *net, uv_timer_cb on_tick, uv_signal_cb on_signal);
void       at_manager_lost(int reason);
void       at_manager_refused(at_client *c, int code, const char *message, void *ctx);
int        at_manager_status(void);

#endif
