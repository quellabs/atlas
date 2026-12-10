/* Tells how a service is doing, for people. No I/O and no clock. */
#ifndef ATLAS_STATUS_H
#define ATLAS_STATUS_H

#include "core/view.h"
#include "services/spec.h"

enum at_status_kind {
    AT_STATUS_WELL,  /* as it should be */
    AT_STATUS_BUSY,  /* on its way */
    AT_STATUS_STUCK, /* not without help, or luck */
};

typedef struct {
    int      kind;
    uint32_t running; /* copies, of the current description */
    char     text[AT_TEXT_MAX + 128];
} at_status;

void at_status_of(const at_view *v, const char *owner, const at_service *s, int supervisor, at_status *out);
int  at_status_leftovers(const at_view *v, const char *owner, const at_services *s);

#endif
