/* What every manager that is a part of Atlas does the same: the supervisor, and
 * the one that runs a program of one's own. */
#ifndef ATLAS_MANAGER_COMMON_H
#define ATLAS_MANAGER_COMMON_H

#include "atlas/session.h"

#include <uv.h>

void       at_manager_options(const char *help, at_client_options *o, const char **masters, const char *id);
at_client *at_manager_connect(at_net *net, const at_client_options *o, const at_client_handlers *handlers);
void       at_manager_loop(at_net *net, uv_timer_cb on_tick, uv_signal_cb on_signal);
void       at_manager_lost(int reason);

#endif
