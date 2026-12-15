/* The web page of a supervisor, on which people can look at the services and
 * change them. See docs/web.md. */
#ifndef ATLAS_WEB_H
#define ATLAS_WEB_H

#include "manager/client/upstream.h"
#include "core/view.h"
#include "services/spec.h"

#define AT_WEB_PORT 7480

typedef struct {
    at_net            *net;
    at_upstream       *upstream;
    const char        *cluster, *id;
    const char        *addr;    /* HOST:PORT to listen on, or NULL for the default */
    const char        *tls_dir; /* or NULL */
    int                fixed;   /* the services come from a file of the supervisor */
    const at_view     *view;    /* everything, also tasks that have ended */
    const at_services *services;
    const int         *connected;
    /* Returns the description of the services, or NULL. */
    const char *(*description)(size_t *len);
    /* Replaces all copies of a service, one after the other. */
    void (*restart)(const char *service);
} at_web_host;

void at_web_start(const at_web_host *host);
void at_web_stop(void);

/* What the master says. */
void at_web_password(const at_document *m);
void at_web_saved(void);
void at_web_log(const at_frame *f);
void at_web_disconnected(void);

/* To be called every second. */
void at_web_tick(void);

#endif
