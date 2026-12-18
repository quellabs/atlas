#include "master/security/logins.h"

#include "cli/files.h"
#include "core/util.h"
#include "net/seal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static uint8_t key[AT_SEAL_KEY];
static int     has_key;
static char   *key_path;

/* ---- the key ---- */

/**
 * Reads the key, if there is one.
 * @param journal  the path of the journal
 */
void at_logins_start(const char *journal) {
    size_t size = strlen(journal) + sizeof ".key", len = 0;
    key_path = at_xcalloc(1, size);
    snprintf(key_path, size, "%s.key", journal);

    char *data = at_read_file(key_path, 1024, &len);
    has_key    = data && len == sizeof key;
    if (has_key) {
        memcpy(key, data, sizeof key);
    } else if (at_path_exists(key_path)) {
        at_log("warning: cannot use %s; to repair the logins for registries, deploy them again", key_path);
    }
    free(data);
}

/**
 * Forgets the key.
 */
void at_logins_stop(void) {
    free(key_path);
    key_path = NULL;
    has_key  = 0;
}

/**
 * Takes over a key, and keeps it.
 * @param data  the key
 * @param len   its length
 * @return      nonzero on success
 */
int at_logins_set_key(const uint8_t *data, size_t len) {
    if (len != sizeof key) {
        return 0;
    }
    if (has_key && memcmp(key, data, len) == 0) {
        return 1;
    }

    memcpy(key, data, len);
    has_key = at_replace_file(key_path, (const char *)data, len, AT_PRIVATE);
    if (!has_key) {
        at_log("cannot write %s", key_path);
    }
    return has_key;
}

/**
 * Makes a key, and keeps it.
 * @return  nonzero on success
 */
int at_logins_make_key(void) {
    uint8_t made[AT_SEAL_KEY];
    return at_seal_make_key(made) && at_logins_set_key(made, sizeof made);
}

/**
 * Gets the key.
 * @return  the key, of AT_SEAL_KEY bytes; or NULL if there is none
 */
const uint8_t *at_logins_key(void) {
    return has_key ? key : NULL;
}

/* ---- the logins: {"ghcr.io": {"username": "...", "password": "..."}};
 * one of Amazon's also has "kind": "aws" ---- */

/**
 * Decrypts the logins.
 * @param d  the document, or NULL
 * @return   the logins, to be closed; or NULL if there are none, or if this
 *           master cannot read them
 */
yyjson_doc *at_logins_open(const at_stored_document *d) {
    at_buf      plain = { 0 };
    yyjson_doc *doc   = NULL;
    if (d && has_key && at_unseal(key, d->data, d->len, &plain)) {
        doc = yyjson_read((const char *)plain.data, plain.len, 0);
    } else if (d) {
        at_log("cannot read the logins for registries: this master does not have their key; deploy them again");
    }
    at_buf_free(&plain);
    return doc;
}

/**
 * Frees the logins.
 * @param doc  the logins, or NULL
 */
void at_logins_close(yyjson_doc *doc) {
    yyjson_doc_free(doc);
}

/**
 * Finds the login for a registry.
 * @param doc       the logins, or NULL
 * @param registry  the registry
 * @return          the login, which points into the logins; without a username
 *                  if there is none
 */
at_login at_logins_find(yyjson_doc *doc, const char *registry) {
    yyjson_val *v        = yyjson_obj_get(yyjson_doc_get_root(doc), registry);
    const char *username = yyjson_get_str(yyjson_obj_get(v, "username"));
    const char *password = yyjson_get_str(yyjson_obj_get(v, "password"));
    const char *kind     = yyjson_get_str(yyjson_obj_get(v, "kind"));
    int         ok       = username && password;
    int         aws      = ok && kind && strcmp(kind, "aws") == 0;
    return (at_login){ registry, ok ? username : "", ok ? password : "", aws ? AT_LOGIN_AWS : AT_LOGIN_PASSWORD };
}

/**
 * Adds, replaces or removes a login.
 * @param d       the document with the logins so far, or NULL
 * @param change  the login; without a username it is removed
 * @param out     set to the new document
 * @return        nonzero on success
 */
int at_logins_change(const at_stored_document *d, const at_login *change, at_buf *out) {
    yyjson_doc     *old = at_logins_open(d);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *all = old ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(old)) : yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, all);

    yyjson_mut_obj_remove_key(all, change->registry);
    if (*change->username) {
        yyjson_mut_val *login = yyjson_mut_obj_add_obj(doc, all, change->registry);
        yyjson_mut_obj_add_str(doc, login, "username", change->username);
        yyjson_mut_obj_add_str(doc, login, "password", change->password);
        if (change->kind == AT_LOGIN_AWS) {
            yyjson_mut_obj_add_str(doc, login, "kind", "aws");
        }
    }

    size_t len;
    char  *text = yyjson_mut_write(doc, 0, &len);
    int    ok   = text && has_key && at_seal(key, text, len, out);
    free(text);
    yyjson_mut_doc_free(doc);
    at_logins_close(old);
    return ok;
}
