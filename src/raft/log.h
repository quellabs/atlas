/* Raft's log: entries with consecutive numbers. Those up to the base have been
 * dropped, because the state machine contains them. */
#ifndef ATLAS_RAFT_LOG_H
#define ATLAS_RAFT_LOG_H

#include "atlas/msg.h"

/* Zero-initialize. */
typedef struct {
    uint64_t  base, base_term;
    at_entry *items; /* the first one comes after the base; they own their data */
    size_t    n, cap;
} at_raft_log;

uint64_t        at_raft_log_last(const at_raft_log *l);
uint64_t        at_raft_log_term(const at_raft_log *l, uint64_t index);
const at_entry *at_raft_log_get(const at_raft_log *l, uint64_t index);

void at_raft_log_add(at_raft_log *l, const at_entry *e);
void at_raft_log_cut(at_raft_log *l, uint64_t index);
void at_raft_log_trim(at_raft_log *l, uint64_t index, uint64_t term);

#endif
