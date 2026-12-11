/* Which cluster this person uses, as "atlas connect" remembers it in
 * .atlas/config.json in their home directory:
 *
 *   {
 *     "masters": ["10.0.0.1:7400", "10.0.0.2:7400"],
 *     "tls":     "alice",          the certificates: a directory, next to the file
 *     "cluster": "atlas"           its name; this is the default
 *   }
 *
 * People add the logins for the registries that their images come from, which
 * "atlas deploy" gives to the cluster:
 *
 *     "registries": {
 *       "ghcr.io":   { "username": "alice", "password": "secret" },
 *       "docker.io": false           remove this one
 *     }
 */
#ifndef ATLAS_SETTINGS_H
#define ATLAS_SETTINGS_H

#include "atlas/msg.h"

typedef struct {
    struct yyjson_doc *doc; /* owns the text, if it was read */
    const char        *masters[AT_MAX_MASTERS];
    size_t             nmasters;
    const char        *tls;                       /* or NULL */
    const char        *cluster;                   /* or NULL */
    at_login           logins[AT_MAX_REGISTRIES]; /* those without a username are to be removed */
    size_t             nlogins;
} at_settings;

int  at_settings_parse(at_settings *s, const char *text, size_t len, char *error, size_t size);
void at_settings_free(at_settings *s);

char *at_settings_path(const char *name);
int   at_settings_read(at_settings *s);
int   at_settings_write(const at_settings *s);
char *at_settings_keep_tls(const char *dir);

#endif
