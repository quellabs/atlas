/* What a manager asks a master's API, from the messages that the supervisor
 * and names send: a message that a session would have carried becomes a call
 * of JSON (docs/managers.md). */
#ifndef ATLAS_OUTBOUND_H
#define ATLAS_OUTBOUND_H

#include "atlas/msg.h"

enum at_outbound_result {
    AT_OUTBOUND_CALL,    /* out is the call */
    AT_OUTBOUND_NONE,    /* there is nothing to ask: a stream has it already */
    AT_OUTBOUND_INVALID, /* the message is not valid, or not one for a manager */
};

int at_outbound_call(uint16_t type, const at_buf *message, at_buf *out);

#endif
