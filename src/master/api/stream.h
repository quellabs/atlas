/* A manager's subscription to the API, as the modules in master/api/ share it:
 * api.c keeps them, events.c turns messages into its events, and calls.c turns
 * its calls into messages. Nothing outside master/api/ sees inside. */
#ifndef ATLAS_API_STREAM_H
#define ATLAS_API_STREAM_H

#include "master/peers/peers.h"
#include "web/http.h"

#define AT_API_CLAIMS 1024 /* claims of a stream that wait for an answer */

/* A claim that waits for an answer. */
typedef struct {
    uint64_t seq;   /* its ID, as the manager gave it */
    at_buf   claim; /* encoded, an at_claim */
} at_api_claim;

typedef struct at_api_stream {
    struct at_api_stream *next;
    at_http_request      *r;    /* the subscription, whose answer the events are; NULL once it has ended */
    at_link              *link; /* how the rest of the master knows the manager */
    char                  id[33];
    int                   started;                 /* its events have begun */
    char                  log_task[AT_ID_MAX + 1]; /* the task whose output it waits for, or "" */
    at_api_claim         *claims;
    size_t                nclaims;
} at_api_stream;

#endif
