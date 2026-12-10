#include "cli/settings.h"

#include "cli/files.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define FOLDER   ".atlas"
#define FILE_MAX (64u * 1024u)

/* ---- the file ---- */

/**
 * Reads the addresses of the masters.
 *
 * @param s  where to put them
 * @param v  the JSON value
 * @return   nonzero if it is valid
 */
static int read_masters(at_settings *s, yyjson_val *v) {
    size_t      i, n;
    yyjson_val *item;
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item) || s->nmasters == AT_MAX_MASTERS) {
            return 0;
        }
        s->masters[s->nmasters++] = yyjson_get_str(item);
    }
    return s->nmasters > 0;
}

/**
 * Reads what was parsed.
 *
 * @param s      the settings, of which the document has been parsed
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_all(at_settings *s, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *value, *root = yyjson_doc_get_root(s->doc);
    yyjson_obj_foreach(root, i, n, key, value) {
        const char *name = yyjson_get_str(key), *text = yyjson_get_str(value);
        int         ok = text && *text;
        if (strcmp(name, "masters") == 0) {
            ok = read_masters(s, value);
        } else if (strcmp(name, "tls") == 0) {
            s->tls = text;
        } else if (strcmp(name, "cluster") == 0) {
            s->cluster = text;
        } else {
            snprintf(error, size, "there is no setting \"%s\"", name);
            return 0;
        }

        if (!ok) {
            snprintf(error, size, "\"%s\" is not valid", name);
            return 0;
        }
    }

    if (!s->nmasters) {
        snprintf(error, size, "there are no \"masters\"");
    }
    return s->nmasters > 0;
}

/**
 * Reads the text of a file of settings.
 *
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
    s->doc = yyjson_read_opts((char *)(uintptr_t)text, len, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM, NULL, &e);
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
 *
 * @param s  the settings
 */
void at_settings_free(at_settings *s) {
    yyjson_doc_free(s->doc);
    memset(s, 0, sizeof *s);
}

/* ---- where it is ---- */

/**
 * Finds something in the directory with our settings. Exits if there is no
 * home directory.
 *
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
 *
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
 * Writes the settings, in place of the ones that were there.
 *
 * @param s  the settings
 * @return   nonzero on success
 */
int at_settings_write(const at_settings *s) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "masters");
    for (size_t i = 0; i < s->nmasters; i++) {
        yyjson_mut_arr_add_str(doc, list, s->masters[i]);
    }
    if (s->tls) {
        yyjson_mut_obj_add_str(doc, root, "tls", s->tls);
    }
    if (s->cluster) {
        yyjson_mut_obj_add_str(doc, root, "cluster", s->cluster);
    }

    size_t len;
    char  *text   = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, &len);
    char  *folder = at_settings_path("");
    char  *path   = at_settings_path("config.json");
    at_make_folder(folder, 0700);
    int ok = text && at_replace_file(path, text, len, AT_PRIVATE);

    free(path);
    free(folder);
    free(text);
    yyjson_mut_doc_free(doc);
    return ok;
}

/**
 * Keeps a copy of someone's certificates with their settings. Exits if it
 * cannot.
 *
 * @param dir  the directory they are in
 * @return     the name of the copy, to be freed
 */
char *at_settings_keep_tls(const char *dir) {
    char *from = at_path_resolve(dir);
    if (!from) {
        at_die("there is no %s", dir);
    }

    /* The copy has the name of the directory itself, whatever the path. */
    const char *name = from;
    for (const char *p = from; *p; p++) {
        if ((*p == '/' || *p == '\\') && p[1]) {
            name = p + 1;
        }
    }

    char *folder = at_settings_path(""), *to = at_path_join(folder, name);
    at_make_folder(folder, 0700);
    char *real = at_path_resolve(to);
    if (!real || strcmp(real, from) != 0) {
        at_copy_certificates(from, to);
    }

    char *out = at_xcalloc(1, strlen(name) + 1);
    strcpy(out, name);
    free(real);
    free(to);
    free(folder);
    free(from);
    return out;
}
