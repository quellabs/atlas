/* What every part of the worker shares: the network, the container system (see
 * runtime.h), the session with
 * the masters, and what this node is and offers. It owns them; the other
 * modules reach them only through these functions. */
#ifndef ATLAS_WORKER_H
#define ATLAS_WORKER_H

#include "atlas/session.h"
#include "worker/runtime.h"

#define AT_POLL_MS       2000           /* how often containers are compared with what the container system has */
#define AT_DNS_MAX       3              /* programs use no more (resolv.conf(5)) */
#define AT_LOOKUP_VOLUME "atlas.lookup" /* the certificate for lookups, for containers (docs/lookup.md) */
#define AT_LOOKUP_MASTER "master"       /* the file in it that says where a master is reached */

/* What this node is and offers, as the options and the container system say. */
typedef struct {
    char         node[AT_ID_MAX + 1];
    char         os[AT_ID_MAX + 1], arch[AT_ID_MAX + 1];
    const char  *masters[16];
    size_t       nmasters;
    uint64_t     keep_ms; /* how long containers that have ended are kept */
    at_resources total;   /* 0 = ask the container system */
    const char  *volumes[AT_MAX_VOLUMES], *volume_paths[AT_MAX_VOLUMES];
    uint32_t     nvolumes;
    const char  *attributes[AT_MAX_ATTRIBUTES]; /* "name=value" */
    uint32_t     nattributes;
    const char  *address;         /* where others reach this machine; NULL = find out */
    const char  *dns[AT_DNS_MAX]; /* what containers ask for names; none = as the container system has it */
    size_t       ndns;
    int          makes_paths; /* the container system creates a volume's directory that does not exist */
} at_worker_settings;

at_worker_settings *at_worker_settings_get(void);
const char         *at_worker_volume(const char *name);
void                at_worker_copy_id(char out[AT_ID_MAX + 1], const char *s);
void                at_worker_open(const char *tls_dir, const at_runtime *runtime);
void                at_worker_close(void);
at_net             *at_worker_net(void);
struct uv_loop_s   *at_worker_loop(void);
const char         *at_worker_cluster(void);
at_client          *at_worker_client(void);
void                at_worker_set_client(at_client *c);
void                at_worker_stop(void);
void                at_worker_fail(void);
int                 at_worker_status(void);

#endif
