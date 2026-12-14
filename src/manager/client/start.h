/* What the managers that are a part of Atlas, the supervisor and names, do the
 * same to connect through the API: one master's address, their certificates
 * and their ID, and stopping when they are refused for good. */
#ifndef ATLAS_START_H
#define ATLAS_START_H

#include "manager/client/upstream.h"

int          at_start_option(const char *name, const char *value, at_upstream_options *o, const char **tls_dir);
void         at_start_options(const char *help, at_upstream_options *o);
at_upstream *at_start_connect(at_net *net, const at_upstream_options *o, const at_upstream_handlers *h);
void         at_start_fatal(at_upstream *u, const char *why, void *ctx);
void         at_start_lost(const char *why);
int          at_start_status(void);

#endif
