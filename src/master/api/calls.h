/* What a manager that uses the API asks: a claim, to stop a task, that it has
 * seen how one ended, for the output of one, or to store its document. Each
 * becomes the message that a session would send, which the master handles the
 * same way. */
#ifndef ATLAS_API_CALLS_H
#define ATLAS_API_CALLS_H

#include "master/api/stream.h"

typedef struct {
    int         status; /* HTTP */
    const char *code;   /* why not, in a word; or NULL */
    char        message[256];
} at_call_answer;

void at_calls_handle(at_api_stream *s, const char *body, size_t len, at_call_answer *a);

#endif
