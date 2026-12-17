#include "atlas/state.h"
#include "core/map.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Checks whether a task in this state has ended.
 * @param state  an at_task_state
 * @return       nonzero if it has
 */
int at_task_final(int state) {
    return state == AT_TASK_EXITED || state == AT_TASK_FAILED || state == AT_TASK_LOST;
}

/**
 * Checks whether a task may move from one state to another.
 * @param from  the state it is in
 * @param to    the state it would move to
 * @return      an at_transition
 */
int at_task_transition(int from, int to) {
    if (from < AT_TASK_CLAIMED || from > AT_TASK_LOST || to < AT_TASK_CLAIMED || to > AT_TASK_LOST) {
        return AT_TRANSITION_INVALID;
    }
    if (from == to) {
        return AT_TRANSITION_SAME;
    }
    return !at_task_final(from) && to > from ? AT_TRANSITION_CHANGED : AT_TRANSITION_INVALID;
}

/**
 * Names a task's state.
 * @param state  an at_task_state
 * @return       the name
 */
const char *at_task_state_name(int state) {
    static const char *const names[] = { "unknown", "claimed", "starting", "running", "exited", "failed", "lost" };
    return state >= AT_TASK_CLAIMED && state <= AT_TASK_LOST ? names[state] : names[0];
}

typedef struct {
    int      role;
    char     id[AT_ID_MAX + 1];
    uint64_t epoch;
    int      removed; /* by an admin, and not let in since */
} fence_entry;

struct at_fence {
    fence_entry *entries;
    size_t       len, cap;
    at_map      *places; /* the place of each entry in entries, plus one, by role and ID */
};

/**
 * Creates a fence that knows no identities yet.
 * @return  the fence, or NULL if out of memory
 */
at_fence *at_fence_create(void) {
    at_fence *f = calloc(1, sizeof(at_fence));
    if (!f) {
        return NULL;
    }
    f->places = at_map_create();
    if (!f->places) {
        free(f);
        return NULL;
    }
    return f;
}

/**
 * Frees a fence.
 * @param f  the fence, or NULL
 */
void at_fence_free(at_fence *f) {
    if (!f) {
        return;
    }
    free(f->entries);
    at_map_free(f->places, NULL);
    free(f);
}

/**
 * Writes a role as the first part of a key in the fence's map.
 * @param role  the at_role
 * @param key   set to it
 */
static void role_key(int role, char key[12]) {
    snprintf(key, 12, "%d", role);
}

/**
 * Finds an identity.
 * @param f     the fence
 * @param role  the at_role
 * @param id    the ID within that role
 * @return      its entry, or NULL
 */
static fence_entry *find(const at_fence *f, int role, const char *id) {
    char key[12];
    role_key(role, key);
    uintptr_t place = (uintptr_t)at_map_get(f->places, key, id);
    return place ? &f->entries[place - 1] : NULL;
}

/**
 * Adds an identity, with epoch 0.
 * @param f     the fence
 * @param role  the at_role
 * @param id    the ID within that role, which is valid
 * @return      its entry, or NULL if there is no memory
 */
static fence_entry *add(at_fence *f, int role, const char *id) {
    if (f->len == f->cap) {
        size_t       cap     = f->cap ? f->cap * 2 : 16;
        fence_entry *entries = realloc(f->entries, cap * sizeof *entries);
        if (!entries) {
            return NULL;
        }
        f->entries = entries;
        f->cap     = cap;
    }

    /* It can be found before it is filled in: nothing looks in between. */
    char key[12];
    role_key(role, key);
    if (!at_map_put(f->places, key, id, (void *)(uintptr_t)(f->len + 1))) {
        return NULL;
    }

    fence_entry *e = &f->entries[f->len++];
    memset(e, 0, sizeof *e);
    e->role = role;
    strcpy(e->id, id); /* at_id_valid checked the length */
    return e;
}

/**
 * Decides whether an instance may act for an identity. An epoch higher than
 * any we know is believed: we may have lost our state, the peer has not.
 * @param f        the fence
 * @param role     the at_role
 * @param id       the ID within that role
 * @param epoch    the epoch it holds, or 0 for a new instance
 * @param granted  set to its epoch from now on
 * @return         AT_OK, or AT_ERR_FENCED if a newer instance has taken over
 */
int at_fence_admit(at_fence *f, int role, const char *id, uint64_t epoch, uint64_t *granted) {
    if (!at_id_valid(id)) {
        return AT_ERR_INVALID;
    }
    fence_entry *e = find(f, role, id);
    if (!e) {
        e = add(f, role, id);
    }
    if (!e) {
        return AT_ERR_NOMEM;
    }

    /* A new instance gets the next epoch. */
    if (epoch == 0) {
        if (e->epoch == UINT64_MAX) {
            return AT_ERR_INVALID;
        }
        epoch = e->epoch + 1;
    }

    /* An older epoch has been replaced; the same or a higher one is believed. */
    if (epoch < e->epoch) {
        return AT_ERR_FENCED;
    }
    e->epoch   = epoch;
    e->removed = 0;
    *granted   = epoch;
    return AT_OK;
}

/**
 * Checks whether this is still the newest instance, as must be done when
 * applying a claim.
 * @param f      the fence
 * @param role   the at_role
 * @param id     the ID within that role
 * @param epoch  the epoch it holds
 * @return       nonzero if it is
 */
int at_fence_current(const at_fence *f, int role, const char *id, uint64_t epoch) {
    const fence_entry *e = find(f, role, id);
    return e && e->epoch == epoch;
}

/**
 * Lists the identities.
 * @param f      the fence
 * @param i      which identity, from 0
 * @param role   set to its role
 * @param id     set to its ID
 * @param epoch  set to its epoch
 * @return       nonzero, or 0 if there are no more
 */
int at_fence_get(const at_fence *f, size_t i, int *role, const char **id, uint64_t *epoch) {
    if (i >= f->len) {
        return 0;
    }
    *role  = f->entries[i].role;
    *id    = f->entries[i].id;
    *epoch = f->entries[i].epoch;
    return 1;
}

/**
 * Marks an identity as removed by an admin, or not. Letting it in again
 * clears the mark.
 * @param f        the fence
 * @param role     the at_role
 * @param id       the ID within that role, which the fence knows
 * @param removed  whether it is
 */
// cppcheck-suppress constParameterPointer ; the entry it changes is f's
void at_fence_set_removed(at_fence *f, int role, const char *id, int removed) {
    fence_entry *e = find(f, role, id);
    if (e) {
        e->removed = removed;
    }
}

/**
 * Tells whether an identity was removed by an admin, and not let in since.
 * @param f     the fence
 * @param role  the at_role
 * @param id    the ID within that role
 * @return      nonzero if it was
 */
int at_fence_removed(const at_fence *f, int role, const char *id) {
    const fence_entry *e = find(f, role, id);
    return e && e->removed;
}
