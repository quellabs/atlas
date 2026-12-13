#include "raft/log.h"

#include "core/util.h"

#include <stdlib.h>
#include <string.h>

/**
 * Tells the number of the last entry.
 * @param l  the log
 * @return   its number
 */
uint64_t at_raft_log_last(const at_raft_log *l) {
    return l->base + l->n;
}

/**
 * Finds an entry.
 * @param l      the log
 * @param index  its number
 * @return       the entry, or NULL if it is not in the log
 */
const at_entry *at_raft_log_get(const at_raft_log *l, uint64_t index) {
    return index > l->base && index <= at_raft_log_last(l) ? &l->items[index - l->base - 1] : NULL;
}

/**
 * Tells the term of an entry. That of the base is known too.
 * @param l      the log
 * @param index  the entry's number
 * @return       its term, or 0 if it is not known
 */
uint64_t at_raft_log_term(const at_raft_log *l, uint64_t index) {
    const at_entry *e = at_raft_log_get(l, index);
    if (e) {
        return e->term;
    }
    return index == l->base ? l->base_term : 0;
}

/**
 * Adds an entry at the end.
 * @param l  the log
 * @param e  the entry, which is copied
 */
void at_raft_log_add(at_raft_log *l, const at_entry *e) {
    if (l->n == l->cap) {
        l->cap   = l->cap ? l->cap * 2 : 64;
        l->items = at_xrealloc(l->items, l->cap * sizeof *l->items);
    }

    /* The log keeps its own copy of the data. */
    at_entry *copy = &l->items[l->n++];
    uint8_t  *data = at_xcalloc(1, e->len + 1u);
    if (e->len) {
        memcpy(data, e->data, e->len);
    }
    *copy      = *e;
    copy->data = data;
}

/**
 * Frees the data of some entries.
 * @param l     the log
 * @param from  the first one, counted from the base
 * @param to    the one after the last
 */
static void free_items(at_raft_log *l, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        free((void *)(uintptr_t)l->items[i].data);
    }
}

/**
 * Drops entries from the end.
 * @param l      the log
 * @param index  the first one to drop, after the base
 */
void at_raft_log_cut(at_raft_log *l, uint64_t index) {
    size_t keep = (size_t)(index - l->base - 1);
    if (keep < l->n) {
        free_items(l, keep, l->n);
        l->n = keep;
    }
}

/**
 * Drops entries from the beginning, and raises the base. If the log does not
 * contain the new base, all entries go: they belong to another history.
 * @param l      the log
 * @param index  the new base
 * @param term   its term
 */
void at_raft_log_trim(at_raft_log *l, uint64_t index, uint64_t term) {
    size_t drop = l->n;
    if (index < l->base) {
        return;
    }
    if (index <= at_raft_log_last(l) && at_raft_log_term(l, index) == term) {
        drop = (size_t)(index - l->base);
    }

    free_items(l, 0, drop);
    l->n -= drop;
    if (l->n) {
        memmove(l->items, l->items + drop, l->n * sizeof *l->items);
    }
    l->base      = index;
    l->base_term = term;
}
