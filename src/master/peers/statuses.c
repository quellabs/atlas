#include "master/peers/statuses.h"

#include "core/util.h"
#include "master/master.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

/* The last status of one manager. */
typedef struct {
    char     id[AT_ID_MAX + 1];
    char    *text;
    size_t   len;
    uint64_t when; /* the loop's clock, when it came */
} status;

static status *all;
static size_t  n;

/**
 * Finds the status of a manager.
 * @param id  its ID
 * @return    the status, or NULL
 */
static status *find(const char *id) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(all[i].id, id) == 0) {
            return &all[i];
        }
    }
    return NULL;
}

/**
 * Keeps what a manager publishes of itself. Only the manager itself may: an
 * admin cannot speak for it.
 * @param l      the manager's link
 * @param f      the message, an at_document named after the manager
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_statuses_set(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || m.len > AT_MAX_STATUS) {
        return 0;
    }
    if (l->role != AT_ROLE_MANAGER || strcmp(m.name, at_link_id(l)) != 0) {
        return 0;
    }

    status *s = find(m.name);
    if (!s) {
        all = at_xrealloc(all, (n + 1) * sizeof *all);
        s   = &all[n++];
        memset(s, 0, sizeof *s);
        strncpy(s->id, m.name, sizeof s->id - 1);
    }

    free(s->text);
    s->text = at_xcalloc(1, m.len + 1);
    s->len  = m.len;
    s->when = uv_now(at_net_loop(at_master_net()));
    memcpy(s->text, m.data, m.len);
    return 1;
}

/**
 * Returns the last status of a manager.
 * @param id      its ID
 * @param len     set to its length
 * @param age_ms  set to how long ago it came
 * @return        the status, or NULL if it has published none to us
 */
const char *at_statuses_get(const char *id, size_t *len, uint64_t *age_ms) {
    const status *s = find(id);
    if (!s) {
        return NULL;
    }
    *len    = s->len;
    *age_ms = uv_now(at_net_loop(at_master_net())) - s->when;
    return s->text;
}

/**
 * Forgets the status of a manager that was removed.
 * @param id  its ID
 */
void at_statuses_forget(const char *id) {
    status *s = find(id);
    if (!s) {
        return;
    }
    free(s->text);
    *s = all[--n];
}

/**
 * Forgets every status: when we start leading, what we kept from an earlier
 * time is out of date, and the managers publish theirs again to us.
 */
void at_statuses_clear(void) {
    for (size_t i = 0; i < n; i++) {
        free(all[i].text);
    }
    free(all);
    all = NULL;
    n   = 0;
}
