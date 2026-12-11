/* What the web page shows, as JSON for its script. */
#ifndef ATLAS_WEB_STATE_H
#define ATLAS_WEB_STATE_H

#include "core/view.h"
#include "services/spec.h"

typedef struct {
    const char        *cluster, *id; /* of the supervisor */
    const at_view     *view;         /* everything, also tasks that have ended */
    const at_services *services;
    const char        *text; /* their description; or NULL */
    size_t             len;
    int                connected; /* to the masters */
    const char        *fixed;     /* why nothing can be changed here, or NULL */
} at_web_state;

void at_web_base(const char *text, size_t len, char out[17]);

char *at_web_state_json(const at_web_state *s, size_t *len);

#endif
