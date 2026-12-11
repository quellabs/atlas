#include "cli/files.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define CERTIFICATE_MAX (64u * 1024u)

/* ---- paths ---- */

/**
 * Checks whether a path says by itself where something is.
 *
 * @param path  the path
 * @return      nonzero if it does
 */
int at_path_absolute(const char *path) {
    return path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':');
}

/**
 * Joins a directory and a name.
 *
 * @param dir   the directory
 * @param name  the name
 * @return      the path, to be freed
 */
char *at_path_join(const char *dir, const char *name) {
    size_t size = strlen(dir) + strlen(name) + 2;
    char  *path = at_xcalloc(1, size);
    snprintf(path, size, "%s/%s", dir, name);
    return path;
}

/**
 * Resolves a path.
 *
 * @param path  the path
 * @return      the same without links or relative parts, to be freed; or NULL
 *              if there is nothing there
 */
char *at_path_resolve(const char *path) {
    uv_fs_t req;
    char   *out = NULL;
    if (uv_fs_realpath(NULL, &req, path, NULL) == 0) {
        out                  = at_path_join(req.ptr, "");
        out[strlen(out) - 1] = '\0';
    }
    uv_fs_req_cleanup(&req);
    return out;
}

/**
 * Checks whether there is something at a path.
 *
 * @param path  the path
 * @return      nonzero if there is
 */
int at_path_exists(const char *path) {
    uv_fs_t req;
    int     found = uv_fs_stat(NULL, &req, path, NULL) == 0;
    uv_fs_req_cleanup(&req);
    return found;
}

/* ---- writing ---- */

/**
 * Makes a directory, unless it exists.
 *
 * @param path  the directory
 * @param mode  who can use it
 */
void at_make_folder(const char *path, int mode) {
    uv_fs_t req;
    uv_fs_mkdir(NULL, &req, path, mode, NULL); /* if it fails, so does writing to it */
    uv_fs_req_cleanup(&req);
}

/**
 * Copies a file. Exits if it cannot.
 *
 * @param from  the file
 * @param to    the copy, which is replaced if it exists
 * @param max   the most it may contain
 * @param mode  who can read it
 */
static void copy_file(const char *from, const char *to, size_t max, int mode) {
    size_t len  = 0;
    char  *text = at_read_file(from, max, &len);
    if (!text) {
        at_die("cannot read %s", from);
    }
    if (!at_replace_file(to, text, len, mode)) {
        at_die("cannot write %s", to);
    }
    free(text);
}

/**
 * Copies the certificates of someone. Exits if it cannot.
 *
 * @param from  the directory they are in
 * @param to    the directory to copy them to, which is made
 */
void at_copy_certificates(const char *from, const char *to) {
    static const char *const names[] = { "ca.pem", "cert.pem", "key.pem" };
    at_make_folder(to, 0700);
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        char *source = at_path_join(from, names[i]), *target = at_path_join(to, names[i]);
        copy_file(source, target, CERTIFICATE_MAX, AT_PRIVATE);
        free(source);
        free(target);
    }
}
