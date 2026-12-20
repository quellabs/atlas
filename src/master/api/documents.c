#include "master/api/documents.h"

#include "core/util.h"
#include "master/api/admin.h"
#include "master/master.h"
#include "master/peers/managers.h"
#include "master/peers/peers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define WAIT_MS 8000 /* less than a follower waits for us */
#define JSON    "application/json"

/* A request to store a document, which waits until the masters have. */
typedef struct pending {
    struct pending  *next;
    at_http_request *r; /* NULL once the browser has gone */
    uint64_t         nonce;
    uv_timer_t       timer;
} pending;

static pending *waiting;

/* ---- reading ---- */

/**
 * Answers with a manager's document and its hash, as the page compares it
 * with the state: {"manager", "hash", "text"}. Not the cluster's own, such as
 * the accounts.
 * @param r        the request
 * @param manager  the manager's ID
 */
void at_documents_get(at_http_request *r, const char *manager) {
    const at_stored_document *d = at_id_valid(manager) && !at_managers_is_reserved(manager) ? at_cluster_document(at_master_cluster(), manager) : NULL;
    char                      hash[17];
    if (!d) {
        at_admin_error(r, 404, "not_found", "that manager has no document", NULL);
        return;
    }

    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    size_t          len;
    at_text_hash(d->data, d->len, hash);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "manager", d->name);
    yyjson_mut_obj_add_strcpy(doc, root, "hash", hash);
    yyjson_mut_obj_add_strn(doc, root, "text", (const char *)d->data, d->len);

    char *json = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, &len);
    yyjson_mut_doc_free(doc);
    at_http_answer(r, json ? 200 : 500, JSON, "", json ? json : "{}", json ? len : 2);
    free(json);
}

/* ---- storing ---- */

/**
 * Frees a request, once its timer is closed.
 * @param h  the timer
 */
static void on_timer_closed(uv_handle_t *h) {
    free(h->data);
}

/**
 * Forgets a request.
 * @param p  the request
 */
static void forget(pending *p) {
    for (pending **at = &waiting; *at; at = &(*at)->next) {
        if (*at == p) {
            *at = p->next;
            break;
        }
    }
    uv_close((uv_handle_t *)&p->timer, on_timer_closed);
}

/**
 * Called when the masters have not stored it in time: leadership may have
 * moved. Whether it was stored, the page sees in the state.
 * @param timer  the request's timer
 */
static void on_timeout(uv_timer_t *timer) {
    pending *p = timer->data;
    at_admin_error(p->r, 504, "not_stored", "the masters did not store it in time; look whether it has changed, and try again", NULL);
    p->r = NULL;
    forget(p);
}

/**
 * Proposes the document, to be stored only if the one there now has the hash
 * that the admin saw: R_DOCUMENT_IF, whose data is that hash and then the
 * document. The masters check it as they apply it, so of two that were made
 * from the same one, only the first is stored.
 * @param r        the request
 * @param manager  the manager's ID
 * @param base     the hash
 * @param text     the document
 * @param len      its length
 */
static void propose(at_http_request *r, const char *manager, const char *base, const char *text, size_t len) {
    pending *p = at_xcalloc(1, sizeof *p);
    char    *data;
    p->r     = r;
    p->nonce = at_peers_nonce();
    p->next  = waiting;
    waiting  = p;

    uv_timer_init(at_net_loop(at_master_net()), &p->timer);
    p->timer.data = p;
    uv_timer_start(&p->timer, on_timeout, WAIT_MS, 0);

    data = at_xcalloc(1, 16 + len);
    memcpy(data, base, 16);
    memcpy(data + 16, text, len);
    at_log("storing a new document for %s, from the web page", manager);
    at_master_commit(R_DOCUMENT_IF, manager, p->nonce, data, 16 + len);
    free(data);
}

/**
 * Handles storing a document: {"manager", "base", "text"}, where base is the
 * hash of the document that it was made from.
 * @param r  the request
 */
void at_documents_set(at_http_request *r) {
    yyjson_doc *doc     = r->body ? yyjson_read(r->body, r->len, 0) : NULL;
    yyjson_val *root    = yyjson_doc_get_root(doc);
    const char *manager = yyjson_get_str(yyjson_obj_get(root, "manager"));
    const char *base    = yyjson_get_str(yyjson_obj_get(root, "base"));
    yyjson_val *text    = yyjson_obj_get(root, "text");
    size_t      len     = yyjson_get_len(text);

    if (!manager || !at_id_valid(manager) || at_managers_is_reserved(manager)) {
        at_admin_error(r, 400, "invalid", "name a manager", NULL);
    } else if (!base || strlen(base) != 16 || !yyjson_is_str(text) || !len || len > AT_MAX_DOCUMENT) {
        at_admin_error(r, 400, "invalid", "a document needs the hash of the one it was made from, and a text that is not empty or too long", NULL);
    } else {
        propose(r, manager, base, yyjson_get_str(text), len);
    }
    yyjson_doc_free(doc);
}

/**
 * Answers the page once the masters have applied what it asked to store.
 * @param nonce  the request's nonce
 * @param ok     nonzero if it was stored; zero if the document had changed
 * @param hash   the hash of the document that is there now
 */
void at_documents_stored(uint64_t nonce, int ok, const char *hash) {
    char json[64];
    for (pending *p = waiting; p; p = p->next) {
        if (p->nonce != nonce) {
            continue;
        }

        if (p->r && ok) {
            int n = snprintf(json, sizeof json, "{\"hash\":\"%s\"}", hash);
            at_http_answer(p->r, 200, JSON, "", json, (size_t)n);
        } else if (p->r) {
            at_admin_error(p->r, 409, "changed", "someone else has changed it in the meantime; look at it again", NULL);
        }
        p->r = NULL;
        forget(p);
        return;
    }
}

/**
 * Forgets a request whose browser has gone. The document may still be stored.
 * @param r  the request
 */
void at_documents_gone(const at_http_request *r) {
    for (pending *p = waiting; p; p = p->next) {
        if (p->r != r) {
            continue;
        }
        p->r = NULL;
        forget(p);
        return;
    }
}

/**
 * Forgets every request, as the master stops.
 */
void at_documents_stop(void) {
    while (waiting) {
        waiting->r = NULL;
        forget(waiting);
    }
}
