/* What a manager that uses the API is told: the messages that the master sends
 * a link, as lines of JSON (docs/managers.md). A claim's answer says which task
 * it is about, so the claims that wait for one are kept with the stream. */
#ifndef ATLAS_API_EVENTS_H
#define ATLAS_API_EVENTS_H

#include "master/api/stream.h"

int  at_events_encode(at_buf *out, at_api_stream *s, uint16_t type, const at_buf *b);
int  at_events_claim_sent(at_api_stream *s, const at_buf *claim, uint64_t seq);
void at_events_forget(at_api_stream *s);

#endif
