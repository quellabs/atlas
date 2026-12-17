/* Lookups from programs in containers (docs/lookup.md), on the port of the
 * manager API: where the copies of a service can be reached, and where the
 * masters are. They take the certificate of the role lookup, or a manager's. Every master
 * answers from its own copy of the state, unless it knows no leader: then it
 * may not have seen what changed, and the program asks another one. */
#ifndef ATLAS_MASTER_LOOKUP_H
#define ATLAS_MASTER_LOOKUP_H

#include "web/http.h"

#define AT_MASTERS_PATH "/api/v1/masters"

int at_lookup_request(at_http_request *r, int secure);

#endif
