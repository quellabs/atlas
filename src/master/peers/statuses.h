/* What each manager publishes of itself, for the admins' web page: a text that
 * the masters do not look inside. The leader keeps the last one of each
 * manager while it leads; it is not saved, and a manager publishes it again
 * when it connects to a new leader. See docs/managers.md. */
#ifndef ATLAS_STATUSES_H
#define ATLAS_STATUSES_H

#include "master/peers/peers.h"

int         at_statuses_set(const at_link *l, const at_frame *f, at_arena *arena);
const char *at_statuses_get(const char *id, size_t *len, uint64_t *age_ms);
void        at_statuses_forget(const char *id);
void        at_statuses_clear(void);

#endif
