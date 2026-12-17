/* The clusters that this person uses, as "atlas init" and "atlas cluster"
 * remember them in .atlas/config.json in their home directory:
 *
 *   {
 *     "current": "prod",                     the one that commands work on
 *     "clusters": {
 *       "prod": {
 *         "masters": ["10.0.0.1:7400"],       where to start looking
 *         "ca":      "/home/alice/ca-prod"   its CA, made by atlas init; or none
 *       }
 *     }
 *   }
 *
 * Each cluster also has a folder .atlas/clusters/NAME, with a copy of this
 * person's certificates in it, and the cluster.json in which commands keep
 * which instance of the cluster this is and where all of its masters are, as
 * workers do: see docs/recovery.md.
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

#define AT_MAX_KNOWN 32 /* clusters */

typedef struct {
    const char *name;
    const char *masters[AT_MAX_MASTERS];
    size_t      nmasters;
    const char *ca; /* or NULL */
} at_known_cluster;

typedef struct {
    struct yyjson_doc *doc;     /* owns the text, if it was read */
    const char        *current; /* or NULL */
    at_known_cluster   clusters[AT_MAX_KNOWN];
    size_t             nclusters;
    at_login           logins[AT_MAX_REGISTRIES]; /* those without a username are to be removed */
    size_t             nlogins;
} at_settings;

int  at_settings_parse(at_settings *s, const char *text, size_t len, char *error, size_t size);
void at_settings_free(at_settings *s);

at_known_cluster *at_settings_find(at_settings *s, const char *name);
at_known_cluster *at_settings_add(at_settings *s, const char *name);
at_known_cluster *at_settings_current(at_settings *s);

char *at_settings_path(const char *name);
int   at_settings_read(at_settings *s);
int   at_settings_write(const at_settings *s);
void  at_settings_keep_identity(const char *cluster, const char *dir);
char *at_settings_identity(const char *cluster);
char *at_settings_instance_file(const char *cluster);
char *at_settings_ca(at_settings *s, const char *help);

#endif
