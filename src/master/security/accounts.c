#include "master/security/accounts.h"

#include "core/util.h"
#include "master/master.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* ---- the document ---- */

/**
 * Reads the accounts: {"name": "scrambled password", ...}.
 * @param d  the document, or NULL if there is none
 * @return   the JSON, to be freed; or NULL if there is none or it is not that
 */
static yyjson_doc *read_accounts(const at_stored_document *d) {
    yyjson_doc *doc = d && d->len ? yyjson_read((const char *)d->data, d->len, 0) : NULL;
    if (doc && !yyjson_is_obj(yyjson_doc_get_root(doc))) {
        yyjson_doc_free(doc);
        return NULL;
    }
    return doc;
}

/**
 * Finds the scrambled password of an account.
 * @param d     the document, or NULL if there is none
 * @param name  the account
 * @param out   set to its scrambled password
 * @return      nonzero if there is such an account
 */
int at_accounts_find(const at_stored_document *d, const char *name, char out[AT_PASSWORD_HASH]) {
    yyjson_doc *doc  = read_accounts(d);
    const char *hash = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), name));
    int         ok   = hash && strlen(hash) < AT_PASSWORD_HASH;
    if (ok) {
        snprintf(out, AT_PASSWORD_HASH, "%s", hash);
    }
    yyjson_doc_free(doc);
    return ok;
}

/**
 * Makes the accounts with one of them set or removed.
 * @param d     the document as it is, or NULL if there is none
 * @param name  the account
 * @param hash  its scrambled password; or NULL to remove it
 * @param out   set to the new document
 * @return      nonzero on success; 0 if there is no such account to remove
 */
int at_accounts_change(const at_stored_document *d, const char *name, const char *hash, at_buf *out) {
    yyjson_doc     *old  = read_accounts(d);
    yyjson_mut_doc *doc  = old ? yyjson_doc_mut_copy(old, NULL) : yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = old ? yyjson_mut_doc_get_root(doc) : yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_doc_free(old);

    /* There is one entry for each name. */
    const yyjson_mut_val *had = yyjson_mut_obj_remove_str(root, name);
    if (hash) {
        yyjson_mut_obj_add_strcpy(doc, root, name, hash);
    }

    size_t len;
    char  *json = (had || hash) ? yyjson_mut_write(doc, 0, &len) : NULL;
    if (json) {
        at_buf_add(out, json, len);
    }
    free(json);
    yyjson_mut_doc_free(doc);
    return json != NULL;
}

/**
 * Finds the scrambled password of an account, as the masters have it now.
 * @param name  the account
 * @param out   set to its scrambled password
 * @return      nonzero if there is such an account
 */
int at_accounts_hash(const char *name, char out[AT_PASSWORD_HASH]) {
    return at_accounts_find(at_cluster_document(at_master_cluster(), AT_ACCOUNTS_DOCUMENT), name, out);
}

/* ---- what admins ask ---- */

/**
 * Handles an admin who sets an account, or removes it. The answer comes once
 * that is committed: see at_accounts_stored.
 * @param l      the admin's link
 * @param f      the message: an at_document named after the account
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_accounts_set(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    char        hash[AT_PASSWORD_HASH] = "";
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || !at_id_valid(m.name) || m.len >= sizeof hash) {
        return 0;
    }
    memcpy(hash, m.data, m.len);
    if (m.len && !at_password_valid(hash)) {
        return 0;
    }

    /* R_DOCUMENT_IF, made from the accounts as they are: of two changes made
     * from the same accounts, the second would drop the first. */
    const at_stored_document *d = at_cluster_document(at_master_cluster(), AT_ACCOUNTS_DOCUMENT);
    at_buf                    b = { 0 };
    char                      base[17];
    at_text_hash(d ? d->data : NULL, d ? d->len : 0, base);
    at_buf_add(&b, base, 16);

    if (!at_accounts_change(d, m.name, m.len ? hash : NULL, &b)) {
        at_peers_outcome(l, AT_MSG_ACCOUNT_SET, f->request_id, 0, "there is no such account");
        at_buf_free(&b);
        return 1;
    }

    at_log("%s the account %s", m.len ? "setting" : "removing", m.name);
    at_master_commit(R_DOCUMENT_IF, AT_ACCOUNTS_DOCUMENT, l->nonce, b.data, b.len);
    at_buf_free(&b);
    return 1;
}

/**
 * Tells an admin whether the account is set or removed, once that is
 * committed.
 * @param nonce  the nonce that the record carries
 * @param ok     zero if the accounts had changed in the meantime
 */
void at_accounts_stored(uint64_t nonce, int ok) {
    at_peers_tell_asker(nonce, AT_MSG_ACCOUNT_SET, ok, ok ? "" : "the accounts were changed at the same time; try again");
}

/**
 * Answers an admin with the names of the accounts, one on each line.
 * @param l  the admin's link
 * @param f  the message
 */
void at_accounts_list(const at_link *l, const at_frame *f) {
    yyjson_doc *doc   = read_accounts(at_cluster_document(at_master_cluster(), AT_ACCOUNTS_DOCUMENT));
    at_buf      names = { 0 }, b = { 0 };
    size_t      i, n;
    yyjson_val *key, *value;
    yyjson_obj_foreach(yyjson_doc_get_root(doc), i, n, key, value) {
        at_buf_add(&names, yyjson_get_str(key), yyjson_get_len(key));
        at_buf_add(&names, "\n", 1);
    }
    yyjson_doc_free(doc);

    at_document m = { AT_ACCOUNTS_DOCUMENT, names.data, (uint32_t)names.len };
    if (at_encode_document(&b, &m) == AT_OK) {
        at_link_send(l, AT_MSG_ACCOUNTS, f->request_id, &b);
    }
    at_buf_free(&names);
    at_buf_free(&b);
}
