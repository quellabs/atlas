/* What a master's API tells a manager, as the messages that the supervisor and
 * names read: an event of JSON (docs/managers.md) becomes the message that a
 * session would have brought. What the JSON leaves out, such as revisions, no
 * manager reads. */
#ifndef ATLAS_INBOUND_H
#define ATLAS_INBOUND_H

#include "atlas/msg.h"

struct yyjson_val;

int at_inbound_event(struct yyjson_val *root, const char *id, uint16_t *type, at_buf *out);

#endif
