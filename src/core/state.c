#include "atlas/state.h"

#include <stdlib.h>
#include <string.h>

int at_task_final(int state) {
    return state == AT_TASK_EXITED || state == AT_TASK_FAILED || state == AT_TASK_LOST;
}

int at_task_transition(int from, int to) {
    if (from < AT_TASK_CLAIMED || from > AT_TASK_LOST || to < AT_TASK_CLAIMED || to > AT_TASK_LOST)
        return AT_TRANSITION_INVALID;
    if (from == to) return AT_TRANSITION_SAME;
    return !at_task_final(from) && to > from ? AT_TRANSITION_CHANGED : AT_TRANSITION_INVALID;
}

const char *at_task_state_name(int state) {
    static const char *const names[] = {"unknown", "claimed", "starting", "running", "exited", "failed", "lost"};
    return state >= AT_TASK_CLAIMED && state <= AT_TASK_LOST ? names[state] : names[0];
}

typedef struct {
    int role;
    char id[AT_ID_MAX + 1];
    uint64_t epoch;
} fence_entry;

struct at_fence {
    fence_entry *entries;
    size_t len, cap;
};

at_fence *at_fence_create(void) {
    return calloc(1, sizeof(at_fence));
}

void at_fence_free(at_fence *f) {
    if (!f) return;
    free(f->entries);
    free(f);
}

static fence_entry *find(const at_fence *f, int role, const char *id) {
    for (size_t i = 0; i < f->len; i++)
        if (f->entries[i].role == role && strcmp(f->entries[i].id, id) == 0) return &f->entries[i];
    return NULL;
}

int at_fence_admit(at_fence *f, int role, const char *id, uint64_t epoch, uint64_t *granted) {
    if (!at_id_valid(id)) return AT_ERR_INVALID;
    fence_entry *e = find(f, role, id);
    if (!e) {
        if (f->len == f->cap) {
            size_t cap = f->cap ? f->cap * 2 : 16;
            fence_entry *entries = realloc(f->entries, cap * sizeof *entries);
            if (!entries) return AT_ERR_NOMEM;
            f->entries = entries;
            f->cap = cap;
        }
        e = &f->entries[f->len++];
        memset(e, 0, sizeof *e);
        e->role = role;
        strcpy(e->id, id); /* at_id_valid checked the length */
    }
    if (epoch == 0) {
        if (e->epoch == UINT64_MAX) return AT_ERR_INVALID;
        epoch = e->epoch + 1;
    }
    if (epoch < e->epoch) return AT_ERR_FENCED;
    e->epoch = epoch;
    *granted = epoch;
    return AT_OK;
}

int at_fence_current(const at_fence *f, int role, const char *id, uint64_t epoch) {
    const fence_entry *e = find(f, role, id);
    return e && e->epoch == epoch;
}
