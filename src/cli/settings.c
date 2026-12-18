#include "cli/settings.h"

#include "cli/files.h"
#include "net/aws.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define FOLDER   ".atlas"
#define FILE_MAX (64u * 1024u)
#define LENIENT  (YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM)

/* ---- the file ---- */

/**
 * Reads the addresses of the masters of a cluster.
 * @param k  where to put them
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_masters(at_known_cluster *k, yyjson_val *v) {
    size_t      i, n;
    yyjson_val *item;
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item) || k->nmasters == AT_MAX_MASTERS) {
            return 0;
        }
        k->masters[k->nmasters++] = yyjson_get_str(item);
    }
    return yyjson_is_arr(v);
}

/**
 * Reads what is remembered of one cluster.
 * @param k      where to put it, with its name
 * @param v      the JSON object
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_cluster(at_known_cluster *k, yyjson_val *v, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *value;

    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name = yyjson_get_str(key), *text = yyjson_get_str(value);
        int         ok = text && *text;

        /* The masters are a list; the CA is text that is not empty. */
        if (strcmp(name, "masters") == 0) {
            ok = read_masters(k, value);
        } else if (strcmp(name, "ca") == 0) {
            k->ca = text;
        } else {
            snprintf(error, size, "the cluster %s has no setting \"%s\"", k->name, name);
            return 0;
        }

        if (!ok) {
            snprintf(error, size, "\"%s\" of the cluster %s is not valid", name, k->name);
            return 0;
        }
    }
    return yyjson_is_obj(v);
}

/**
 * Reads the clusters.
 * @param s      where to put them
 * @param v      the JSON object
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if they are valid
 */
static int read_clusters(at_settings *s, yyjson_val *v, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *value;

    yyjson_obj_foreach(v, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        if (!at_id_valid(name) || s->nclusters == AT_MAX_KNOWN) {
            snprintf(error, size, "\"%s\" is not the name of a cluster, or there are too many", name);
            return 0;
        }

        at_known_cluster *k = &s->clusters[s->nclusters++];
        k->name             = name;
        if (!read_cluster(k, value, error, size)) {
            return 0;
        }
    }
    return yyjson_is_obj(v);
}

/**
 * Reads two texts of an object that has those and nothing else.
 * @param v      the object
 * @param first  the name of the first
 * @param a      set to the first
 * @param second the name of the second
 * @param b      set to the second
 * @return       nonzero if both are there, not empty and not too long
 */
static int read_pair(yyjson_val *v, const char *first, const char **a, const char *second, const char **b) {
    *a     = yyjson_get_str(yyjson_obj_get(v, first));
    *b     = yyjson_get_str(yyjson_obj_get(v, second));
    int ok = *a && *b && **a && **b && yyjson_obj_size(v) == 2;
    return ok && strlen(*a) <= AT_TEXT_MAX && strlen(*b) <= AT_LOGIN_MAX;
}

/**
 * Reads Google's key files of service accounts, which are the passwords with
 * the username "_json_key". A relative path is in the folder of our settings.
 * Those that were read are not read again.
 * @param s      the settings
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if all could be read
 */
int at_settings_read_keys(at_settings *s, char *error, size_t size) {
    for (size_t i = 0; i < s->nlogins; i++) {
        if (!s->key_files[i] || s->files[i]) {
            continue;
        }

        char  *where = at_settings_path(s->key_files[i]);
        size_t len   = 0;
        char  *text  = at_read_file(where, AT_LOGIN_MAX, &len);
        if (!text || len == 0 || strlen(text) != len) {
            snprintf(error, size, "%s: cannot read Google's key file %s", s->logins[i].registry, where);
            free(where);
            free(text);
            return 0;
        }

        free(where);
        s->files[i]           = text;
        s->logins[i].password = text;
    }
    return 1;
}

/**
 * Reads a login in one of the forms that people write: a username and a
 * password; Google's key file; Azure's service principal; or Amazon's
 * access key (docs/guide.md).
 * @param s      where to keep the path of a key file
 * @param name   the registry
 * @param v      the JSON object
 * @param l      set to the login
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_form(at_settings *s, const char *name, yyjson_val *v, at_login *l, char *error, size_t size) {
    yyjson_val *google = yyjson_obj_get(v, "google"), *azure = yyjson_obj_get(v, "azure"), *aws = yyjson_obj_get(v, "aws");
    const char *a, *b;

    /* Google's key file is read only when it is needed. */
    if (yyjson_obj_size(v) == 1 && yyjson_is_str(google) && *yyjson_get_str(google)) {
        s->key_files[s->nlogins] = yyjson_get_str(google);
        *l                       = (at_login){ name, "_json_key", "", AT_LOGIN_PASSWORD };
        return 1;
    }
    if (yyjson_obj_size(v) == 1 && read_pair(azure, "client_id", &a, "client_secret", &b)) {
        *l = (at_login){ name, a, b, AT_LOGIN_PASSWORD };
        return 1;
    }

    /* Amazon's region is in the name of the registry. */
    char host[AT_REGISTRY_MAX + 1], region[AT_REGISTRY_MAX + 1];
    if (yyjson_obj_size(v) == 1 && read_pair(aws, "access_key", &a, "secret_key", &b)) {
        *l = (at_login){ name, a, b, AT_LOGIN_AWS };
        if (!at_aws_api(name, region, host)) {
            snprintf(error, size, "\"%s\" is not one of Amazon's registries, which are called ACCOUNT.dkr.ecr.REGION.amazonaws.com", name);
            return 0;
        }
        return 1;
    }

    if (!read_pair(v, "username", &a, "password", &b)) {
        snprintf(error, size, "\"%s\" needs a \"username\" and a \"password\"; or \"google\", \"azure\" or \"aws\" (see docs/guide.md); and nothing else", name);
        return 0;
    }
    *l = (at_login){ name, a, b, AT_LOGIN_PASSWORD };
    return 1;
}

/**
 * Reads the login for a registry.
 * @param s      where to put it
 * @param name   the registry
 * @param v      the JSON value: the login, or false to remove it
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_login(at_settings *s, const char *name, yyjson_val *v, char *error, size_t size) {
    if (!at_registry_valid(name)) {
        snprintf(error, size, "\"%s\" is not a registry: write only its name, such as ghcr.io; or docker.io for Docker Hub", name);
        return 0;
    }
    if (s->nlogins == AT_MAX_REGISTRIES) {
        snprintf(error, size, "there are too many registries");
        return 0;
    }

    at_login l = { name, "", "", AT_LOGIN_PASSWORD };
    if (!yyjson_is_false(v) && !read_form(s, name, v, &l, error, size)) {
        return 0;
    }
    s->logins[s->nlogins++] = l;
    return 1;
}

/**
 * Reads the logins for registries.
 * @param s      where to put them
 * @param v      the JSON value
 * @param error  set to what is wrong, if it is in one of them
 * @param size   room in error
 * @return       nonzero if they are valid
 */
static int read_logins(at_settings *s, yyjson_val *v, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *item;
    yyjson_obj_foreach(v, i, n, key, item) {
        if (!read_login(s, yyjson_get_str(key), item, error, size)) {
            return 0;
        }
    }
    return yyjson_is_obj(v);
}

/**
 * Reads one setting.
 * @param s      where to put it
 * @param name   its name
 * @param value  the JSON value
 * @param error  set to what is wrong, if it is a setting that does not exist
 *               or something in it
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_setting(at_settings *s, const char *name, yyjson_val *value, char *error, size_t size) {
    if (strcmp(name, "current") == 0) {
        s->current = yyjson_get_str(value);
        return s->current != NULL;
    }
    if (strcmp(name, "clusters") == 0) {
        return read_clusters(s, value, error, size);
    }
    if (strcmp(name, "registries") == 0) {
        return read_logins(s, value, error, size);
    }

    snprintf(error, size, "there is no setting \"%s\"", name);
    return 0;
}

/**
 * Reads what was parsed.
 * @param s      the settings, of which the document has been parsed
 * @param error  set to what is wrong; empty when called
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_all(at_settings *s, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *value, *root = yyjson_doc_get_root(s->doc);
    if (!yyjson_is_obj(root)) {
        snprintf(error, size, "it is not a JSON object");
        return 0;
    }

    /* What is wrong is said as precisely as is known. */
    yyjson_obj_foreach(root, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        if (read_setting(s, name, value, error, size)) {
            continue;
        }
        if (!*error) {
            snprintf(error, size, "\"%s\" is not valid", name);
        }
        return 0;
    }

    if (s->current && !at_settings_current(s)) {
        snprintf(error, size, "the current cluster %s is not one of the \"clusters\"", s->current);
        return 0;
    }
    return 1;
}

/**
 * Reads the text of a file of settings.
 * @param s      set to the settings; to be freed, if the text is valid
 * @param text   the text
 * @param len    its length
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
int at_settings_parse(at_settings *s, const char *text, size_t len, char *error, size_t size) {
    yyjson_read_err e;
    memset(s, 0, sizeof *s);
    *error = '\0';
    s->doc = yyjson_read_opts((char *)(uintptr_t)text, len, LENIENT, NULL, &e);
    if (!s->doc) {
        snprintf(error, size, "%s", e.msg);
        return 0;
    }

    int ok = read_all(s, error, size);
    if (!ok) {
        at_settings_free(s);
    }
    return ok;
}

/**
 * Frees settings.
 * @param s  the settings
 */
void at_settings_free(at_settings *s) {
    yyjson_doc_free(s->doc);
    for (size_t i = 0; i < AT_MAX_REGISTRIES; i++) {
        free(s->files[i]);
    }
    memset(s, 0, sizeof *s);
}

/* ---- where it is ---- */

/**
 * Finds something in the directory with our settings. Exits if there is no
 * home directory.
 * @param name  its name, or "" for the directory itself; or an absolute path,
 *              which stays as it is
 * @return      its path, to be freed
 */
char *at_settings_path(const char *name) {
    char   home[1024];
    size_t size = sizeof home;
    if (at_path_absolute(name)) {
        char *copy = at_xcalloc(1, strlen(name) + 1);
        return strcpy(copy, name);
    }
    if (uv_os_homedir(home, &size) != 0) {
        at_die("cannot find your home directory");
    }

    char *folder = at_path_join(home, FOLDER);
    if (!*name) {
        return folder;
    }
    char *path = at_path_join(folder, name);
    free(folder);
    return path;
}

/**
 * Reads the settings, if there are any. Exits if they are not valid.
 * @param s  set to the settings; to be freed
 * @return   nonzero if there are any
 */
int at_settings_read(at_settings *s) {
    size_t len;
    char   error[256];
    char  *path = at_settings_path("config.json");
    char  *text = at_read_file(path, FILE_MAX, &len);
    if (!text && at_path_exists(path)) {
        at_die("cannot read %s", path);
    }
    if (text && !at_settings_parse(s, text, len, error, sizeof error)) {
        at_die("%s: %s", path, error);
    }

    int found = text != NULL;
    free(text);
    free(path);
    return found;
}

/* ---- writing ---- */

/**
 * Keeps the registries that are in the file now: a person has put them there.
 * @param doc   the new settings
 * @param root  their JSON object
 * @param path  the file
 */
static void keep_registries(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *path) {
    size_t      len  = 0;
    char       *text = at_read_file(path, FILE_MAX, &len);
    yyjson_doc *old  = text ? yyjson_read_opts(text, len, LENIENT, NULL, NULL) : NULL;
    yyjson_val *v    = yyjson_obj_get(yyjson_doc_get_root(old), "registries");
    if (v) {
        yyjson_mut_obj_add_val(doc, root, "registries", yyjson_val_mut_copy(doc, v));
    }
    yyjson_doc_free(old);
    free(text);
}

/**
 * Adds what is remembered of a cluster.
 * @param doc   the new settings
 * @param list  their object of clusters
 * @param k     the cluster
 */
static void write_cluster(yyjson_mut_doc *doc, yyjson_mut_val *list, const at_known_cluster *k) {
    yyjson_mut_val *obj     = yyjson_mut_obj_add_obj(doc, list, k->name);
    yyjson_mut_val *masters = yyjson_mut_obj_add_arr(doc, obj, "masters");
    for (size_t i = 0; i < k->nmasters; i++) {
        yyjson_mut_arr_add_str(doc, masters, k->masters[i]);
    }
    if (k->ca) {
        yyjson_mut_obj_add_str(doc, obj, "ca", k->ca);
    }
}

/**
 * Writes the settings, in place of the ones that were there.
 * @param s  the settings
 * @return   nonzero on success
 */
int at_settings_write(const at_settings *s) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (s->current) {
        yyjson_mut_obj_add_str(doc, root, "current", s->current);
    }
    yyjson_mut_val *list = yyjson_mut_obj_add_obj(doc, root, "clusters");
    for (size_t i = 0; i < s->nclusters; i++) {
        write_cluster(doc, list, &s->clusters[i]);
    }

    size_t len;
    char  *folder = at_settings_path("");
    char  *path   = at_settings_path("config.json");
    keep_registries(doc, root, path);
    char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, &len);
    at_make_folder(folder, 0700);
    int ok = text && at_replace_file(path, text, len, AT_PRIVATE);

    free(path);
    free(folder);
    free(text);
    yyjson_mut_doc_free(doc);
    return ok;
}

/**
 * Finds the folder of a cluster, with this person's certificates and the
 * cluster.json of the atlas command.
 * @param cluster  the cluster
 * @param name     a file in it, or "" for the folder itself
 * @return         its path, to be freed
 */
static char *cluster_path(const char *cluster, const char *name) {
    char rel[AT_ID_MAX + 64];
    snprintf(rel, sizeof rel, "clusters/%s%s%s", cluster, *name ? "/" : "", name);
    return at_settings_path(rel);
}

/**
 * Makes the folder of a cluster, unless it is there.
 * @param cluster  the cluster
 * @return         its path, to be freed
 */
static char *make_cluster_folder(const char *cluster) {
    char *top = at_settings_path(""), *all = at_settings_path("clusters"), *dir = cluster_path(cluster, "");
    at_make_folder(top, 0700);
    at_make_folder(all, 0700);
    at_make_folder(dir, 0700);
    free(all);
    free(top);
    return dir;
}

/**
 * Keeps a copy of someone's certificates for a cluster, so that commands do not
 * depend on the folder that they were made in. Exits if it cannot.
 * @param cluster  the cluster
 * @param dir      the folder they are in
 */
void at_settings_keep_identity(const char *cluster, const char *dir) {
    char *from = at_path_resolve(dir);
    if (!from) {
        at_die("there is no %s", dir);
    }

    char *to   = make_cluster_folder(cluster);
    char *real = at_path_resolve(to);
    if (!real || strcmp(real, from) != 0) {
        at_copy_certificates(from, to);
    }
    free(real);
    free(to);
    free(from);
}

/**
 * Finds this person's certificates for a cluster.
 * @param cluster  the cluster
 * @return         their folder, to be freed; or NULL if there are none
 */
char *at_settings_identity(const char *cluster) {
    char *cert  = cluster_path(cluster, "cert.pem");
    int   found = at_path_exists(cert);
    free(cert);
    return found ? cluster_path(cluster, "") : NULL;
}

/**
 * Finds the file in which commands keep which instance of a cluster they work
 * on, and its masters. Makes its folder.
 * @param cluster  the cluster
 * @return         its path, to be freed
 */
char *at_settings_instance_file(const char *cluster) {
    free(make_cluster_folder(cluster));
    return cluster_path(cluster, "cluster.json");
}

/* ---- the clusters ---- */

/**
 * Finds a cluster that is remembered.
 * @param s     the settings
 * @param name  its name
 * @return      the cluster, or NULL
 */
at_known_cluster *at_settings_find(at_settings *s, const char *name) {
    for (size_t i = 0; name && i < s->nclusters; i++) {
        if (strcmp(s->clusters[i].name, name) == 0) {
            return &s->clusters[i];
        }
    }
    return NULL;
}

/**
 * Finds a cluster, or starts to remember it. Exits if there are too many.
 * @param s     the settings
 * @param name  its name, which must stay
 * @return      the cluster
 */
at_known_cluster *at_settings_add(at_settings *s, const char *name) {
    at_known_cluster *k = at_settings_find(s, name);
    if (k) {
        return k;
    }
    if (s->nclusters == AT_MAX_KNOWN) {
        at_die("this computer knows too many clusters already");
    }

    k = &s->clusters[s->nclusters++];
    memset(k, 0, sizeof *k);
    k->name = name;
    return k;
}

/**
 * Finds the current cluster: the one that commands work on.
 * @param s  the settings
 * @return   the cluster, or NULL if there is none
 */
at_known_cluster *at_settings_current(at_settings *s) {
    return at_settings_find(s, s->current);
}

/**
 * Finds the CA of the current cluster, which makes certificates and signs.
 * Exits if this computer does not have it.
 * @param s     the settings, which have been read
 * @param help  the command that explains how it is used
 * @return      the CA's directory, to be freed
 */
char *at_settings_ca(at_settings *s, const char *help) {
    const at_known_cluster *k = at_settings_current(s);
    if (!k) {
        at_misuse(help, "which cluster? First: atlas init NAME, and atlas cluster NAME --master ADDRESS");
    }
    if (!k->ca) {
        at_misuse(help, "this computer does not have the CA of the cluster %s: do this where atlas init %s was run", k->name, k->name);
    }

    char *dir = at_settings_path(k->ca), *key = at_path_join(dir, "ca-key.pem");
    if (!at_path_exists(key)) {
        at_die("there is no %s, the key of the cluster %s: was the folder moved? Then run atlas init %s where it is now", key, k->name, k->name);
    }
    free(key);
    return dir;
}
