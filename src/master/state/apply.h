/* Applies the records that the masters have committed to the cluster state,
 * and tells the peers concerned. Every master applies every record alike, also
 * old ones after a start; only the leader has peers to tell. This module also
 * saves the state as a snapshot, and reads it back. */
#ifndef ATLAS_APPLY_H
#define ATLAS_APPLY_H

#include "core/util.h"
#include "master/state/record.h"

void at_apply_commit(const at_record *r, void *ctx);
void at_apply_check(const at_record *r, void *ctx);
void at_apply_save(at_buf *out, void *ctx);
void at_apply_restore(const uint8_t *data, size_t len, void *ctx);

#endif
