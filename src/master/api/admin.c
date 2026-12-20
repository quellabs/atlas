#include "master/api/admin.h"

#include "core/util.h"
#include "master/api/documents.h"
#include "master/api/forward.h"
#include "master/api/output.h"
#include "master/api/sessions.h"
#include "master/master.h"
#include "master/peers/managers.h"
#include "master/peers/statuses.h"
#include "master/peers/watch.h"
#include "master/security/accounts.h"
#include "web/cluster.h"
#include "web/files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <yyjson.h>

#define PAGE   "/admin/"
#define STATE  "/admin/state"
#define STOP   "/admin/stop"
#define LOGS   "/admin/logs?task=" /* owner/id */
#define DOC    "/admin/document"
#define DOC_OF DOC "?manager="
#define LOGIN  "/admin/login"
#define LOGOUT "/admin/logout"
#define ME     "/admin/me"
#define JSON   "application/json"
#define LOCAL  "local" /* Atlas-Account without TLS: the follower's own machine asks */

/* What a request of the page is. */
enum {
    NONE,
    HOME,
    FILE_,
    SESSION, /* logging in or out, or who is logged in: the master that was opened answers */
    ASK      /* what only the leader answers */
};

/* ---- answering ---- */

/**
 * Answers with an error: {"error": message, "code": code}, and "where" the
 * leader is. A redirect, which only a master that passes a request on gets,
 * leads to the same path there.
 * @param r        the request
 * @param status   the HTTP status
 * @param code     why, in a word
 * @param message  for people
 * @param where    the leader's API address; or NULL
 */
void at_admin_error(at_http_request *r, int status, const char *code, const char *message, const char *where) {
    char            location[AT_ADDR_MAX + sizeof r->url + 32] = "";
    yyjson_mut_doc *doc                                        = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o                                          = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, o);
    yyjson_mut_obj_add_str(doc, o, "error", message);
    yyjson_mut_obj_add_str(doc, o, "code", code);
    if (where) {
        yyjson_mut_obj_add_str(doc, o, "where", where);
    }

    if (status == 307) {
        snprintf(location, sizeof location, "Location: %s://%s%s\r\n", at_net_tls(at_master_net()) ? "https" : "http", where, r->url);
    }
    size_t len;
    char  *json = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    at_http_answer(r, status, JSON, location, json, len);
    free(json);
}

/**
 * Answers with one of the page's own files, or sends who asks for the master
 * itself to the page.
 * @param r  the request
 */
static void send_file(at_http_request *r) {
    if (strcmp(r->url, "/") == 0) {
        at_http_answer(r, 302, "text/plain", "Location: " PAGE "\r\n", "", 0);
    } else if (strcmp(r->url, PAGE) == 0) {
        at_http_answer(r, 200, "text/html; charset=utf-8", "", at_web_page_html, at_web_page_html_len);
    } else if (strcmp(r->url, "/page.css") == 0) {
        at_http_answer(r, 200, "text/css; charset=utf-8", "", at_web_page_css, at_web_page_css_len);
    } else {
        at_http_answer(r, 200, "text/javascript; charset=utf-8", "", at_web_page_js, at_web_page_js_len);
    }
}

/* ---- who asks ---- */

/**
 * Tells what a request is: for one of the page's files, about the session,
 * or the page asking the master something.
 * @param r  the request
 * @return   NONE if it is not the page's at all, HOME, FILE_, SESSION or ASK
 */
static int kind_of(const at_http_request *r) {
    int get = strcmp(r->method, "GET") == 0, post = strcmp(r->method, "POST") == 0;
    if (get && strcmp(r->url, "/") == 0) {
        return HOME;
    }
    if (get && (strcmp(r->url, PAGE) == 0 || strcmp(r->url, "/page.css") == 0 || strcmp(r->url, "/page.js") == 0)) {
        return FILE_;
    }
    if ((get && strcmp(r->url, ME) == 0) || (post && (strcmp(r->url, LOGIN) == 0 || strcmp(r->url, LOGOUT) == 0))) {
        return SESSION;
    }

    /* What the page asks: the state, the output of a task, a document, a
     * stop, or storing a document. */
    if (get && (strcmp(r->url, STATE) == 0 || strncmp(r->url, LOGS, strlen(LOGS)) == 0 || strncmp(r->url, DOC_OF, strlen(DOC_OF)) == 0)) {
        return ASK;
    }
    if (post && (strcmp(r->url, STOP) == 0 || strcmp(r->url, DOC) == 0)) {
        return ASK;
    }
    return NONE;
}

/**
 * Checks whether a master is one of the cluster's now. One that was removed
 * keeps its certificate, but is not.
 * @param id  its ID
 * @return    nonzero if it is
 */
static int is_member(const char *id) {
    const at_raft_members *m = at_replica_members(at_master_replica());
    for (size_t i = 0; m && i < m->n; i++) {
        if (strcmp(m->members[i].id, id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks who passes on what the page asks, with TLS: a master that belongs to
 * the cluster now, for an account that is still there. That master has
 * checked the person's session; we cannot.
 * @param r  the request
 * @return   NULL, or why not
 */
static const char *forwarder_may_not_secure(const at_http_request *r) {
    char hash[AT_PASSWORD_HASH];
    if (strcmp(r->role, "master") != 0 || !is_member(r->id)) {
        return "only a master of this cluster passes on what the page asks";
    }
    if (at_cluster_is_blocked(at_master_cluster(), r->id, r->made)) {
        return "this certificate has been blocked";
    }
    return at_accounts_hash(r->account, hash) ? NULL : "there is no such account";
}

/**
 * Checks who passes on what the page asks. Without TLS that is a master on
 * this machine, as only this machine can connect.
 * @param r  the request
 * @return   NULL, or why not
 */
static const char *forwarder_may_not(const at_http_request *r) {
    if (at_net_tls(at_master_net())) {
        return forwarder_may_not_secure(r);
    }
    if (!r->loopback) {
        return "without TLS, only this machine may connect";
    }
    return strcmp(r->account, LOCAL) != 0 ? "Atlas-Account is not \"" LOCAL "\" without TLS" : NULL;
}

/**
 * Checks that a name for this machine is in the address, without TLS: a site
 * whose name leads here (DNS rebinding) would have its own name in it.
 * @param host  the header Host
 * @return      nonzero if it is such a name
 */
static int names_this_machine(const char *host) {
    static const char *const names[] = { "localhost", "127.", "[::1]" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        size_t n = strlen(names[i]);
        if (strncmp(host, names[i], n) == 0 && strspn(host + n, "0123456789.:") == strlen(host + n)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks who may use the page without TLS: anyone on this machine, as anyone
 * there may use atlas, at an address that names it. With TLS anyone may load
 * it, and has to log in.
 * @param r  the request
 * @return   NULL, or why not
 */
static const char *browser_may_not(const at_http_request *r) {
    if (at_net_tls(at_master_net())) {
        return NULL;
    }
    if (!r->loopback) {
        return "without TLS, only this machine may connect";
    }
    return names_this_machine(r->host) ? NULL : "without TLS, open the page at localhost or 127.0.0.1";
}

/* ---- what is asked ---- */

/**
 * Adds what the masters have of a manager besides what WATCH tells: the hash
 * and size of its document, and what it last published of itself, with how
 * many seconds ago.
 * @param doc      the JSON
 * @param o        the manager
 * @param manager  its ID
 */
static void add_texts(yyjson_mut_doc *doc, yyjson_mut_val *o, const char *manager) {
    const at_stored_document *d = at_cluster_document(at_master_cluster(), manager);
    if (d) {
        char hash[17];
        at_text_hash(d->data, d->len, hash);
        yyjson_mut_obj_add_strcpy(doc, o, "document", hash);
    }

    size_t      len;
    uint64_t    age;
    const char *status = at_statuses_get(manager, &len, &age);
    if (status) {
        yyjson_mut_obj_add_strn(doc, o, "published", status, len);
        yyjson_mut_obj_add_uint(doc, o, "published_age", age / 1000);
    }
}

/**
 * Answers with what the page shows: the leader's own state of the cluster.
 * @param r  the request
 */
static void send_state(at_http_request *r) {
    at_view v = { 0 };
    size_t  len;
    at_watch_view(&v);
    char *json = at_web_cluster_json(at_net_cluster(at_master_net()), &v, add_texts, &len);
    at_view_clear(&v);

    if (!json) {
        at_admin_error(r, 500, "internal", "the state could not be written", NULL);
        return;
    }
    at_http_answer(r, 200, JSON, "", json, len);
    free(json);
}

/**
 * Stops a task, as atlas stop does, with the same record. One that is
 * stopping already is asked again, which changes nothing.
 * @param r  the request
 * @param m  the task
 */
static void stop_ref(at_http_request *r, const at_task_ref *m) {
    const at_cluster_task *t = at_cluster_find_task(at_master_cluster(), m->owner, m->id);
    at_buf                 b = { 0 };
    if (!t) {
        at_admin_error(r, 404, "not_found", "there is no such task", NULL);
        return;
    }
    if (at_task_final(t->state)) {
        at_admin_error(r, 409, "ended", "it has already ended", NULL);
        return;
    }

    if (at_encode_task_ref(&b, m) != AT_OK) {
        at_buf_free(&b);
        at_admin_error(r, 400, "invalid", "that is not a task", NULL);
        return;
    }
    at_managers_admin_stop(b.data, b.len);
    at_buf_free(&b);
    at_http_answer(r, 202, JSON, "", "{}", 2);
}

/**
 * Handles a stop: {"owner": ..., "id": ...}.
 * @param r  the request
 */
static void stop_task(at_http_request *r) {
    yyjson_doc *doc  = r->body ? yyjson_read(r->body, r->len, 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc);
    at_task_ref m    = { yyjson_get_str(yyjson_obj_get(root, "owner")), yyjson_get_str(yyjson_obj_get(root, "id")) };
    if (!m.owner || !m.id) {
        at_admin_error(r, 400, "invalid", "a stop names the task's \"owner\" and \"id\"", NULL);
    } else {
        stop_ref(r, &m);
    }
    yyjson_doc_free(doc);
}

/**
 * Handles a request for the output of a task, as atlas logs asks for it.
 * @param r  the request: LOGS, then owner/id
 */
static void send_output(at_http_request *r) {
    char        owner[AT_ID_MAX + 1];
    const char *task  = r->url + strlen(LOGS);
    const char *slash = strchr(task, '/');
    if (!slash || (size_t)(slash - task) >= sizeof owner) {
        at_admin_error(r, 400, "invalid", "name the task as owner/id", NULL);
        return;
    }

    snprintf(owner, sizeof owner, "%.*s", (int)(slash - task), task);
    if (!at_id_valid(owner) || !at_id_valid(slash + 1)) {
        at_admin_error(r, 400, "invalid", "that is not a task", NULL);
        return;
    }
    at_task_ref m = { owner, slash + 1 };
    at_output_ask(r, &m);
}

/**
 * Answers what the page asks, as the leader.
 * @param r  the request
 */
static void answer_ask(at_http_request *r) {
    /* What changes something. */
    if (strcmp(r->url, STOP) == 0) {
        stop_task(r);
        return;
    }
    if (strcmp(r->url, DOC) == 0) {
        at_documents_set(r);
        return;
    }

    /* What only reads. */
    if (strcmp(r->url, STATE) == 0) {
        send_state(r);
    } else if (strncmp(r->url, DOC_OF, strlen(DOC_OF)) == 0) {
        at_documents_get(r, r->url + strlen(DOC_OF));
    } else {
        send_output(r);
    }
}

/**
 * Handles what the page asks, which only the leader answers. A follower
 * passes it on, for the account; one that gets it passed on sends it to the
 * leader instead, so that it goes no further.
 * @param r          the request
 * @param account    who asks: an account, or "local" without TLS
 * @param forwarded  whether another master passed it on
 */
static void ask(at_http_request *r, const char *account, int forwarded) {
    const char *leader = at_replica_leader_api(at_master_replica());
    if (at_replica_removed(at_master_replica())) {
        at_admin_error(r, 410, "removed", "this master was removed from the cluster: open the page of another master", NULL);
        return;
    }
    if (at_master_stopping()) {
        at_admin_error(r, 503, "stopping", "this master is stopping; try again in a moment", NULL);
        return;
    }

    if (!at_master_leading() && forwarded) {
        at_admin_error(r, leader ? 307 : 503, leader ? "not_leader" : "no_leader", leader ? "this master is not the leader" : "no master leads at the moment; try again", leader);
        return;
    }
    if (!at_master_leading()) {
        at_forward(r, account);
        return;
    }
    answer_ask(r);
}

/**
 * Answers who is logged in: {"account": name}; {"account": null} without
 * TLS, where nobody logs in.
 * @param r  the request
 */
static void send_me(at_http_request *r) {
    char account[64], body[128];
    if (!at_net_tls(at_master_net())) {
        at_http_answer(r, 200, JSON, "", "{\"account\":null}", 16);
        return;
    }
    if (!at_sessions_account(r, account)) {
        at_admin_error(r, 401, "log_in", "Log in first.", NULL);
        return;
    }

    int n = snprintf(body, sizeof body, "{\"account\":\"%s\"}", account);
    at_http_answer(r, 200, JSON, "", body, (size_t)n);
}

/**
 * Handles logging in or out, or the question who is logged in.
 * @param r  the request
 */
static void session_request(at_http_request *r) {
    if (strcmp(r->url, ME) == 0) {
        send_me(r);
    } else if (!at_net_tls(at_master_net())) {
        at_admin_error(r, 404, "no_login", "without TLS, nobody logs in to the page", NULL);
    } else if (strcmp(r->url, LOGIN) == 0) {
        at_sessions_login(r);
    } else {
        at_sessions_logout(r);
    }
}

/**
 * Handles what a browser asks of the web page: its files, logging in, and
 * what the page asks the cluster, for the account that is logged in.
 * @param r  the request
 */
void at_admin_page(at_http_request *r) {
    int         kind = kind_of(r);
    const char *why  = browser_may_not(r);
    char        account[64];
    if (kind == NONE || why) {
        at_admin_error(r, why ? 403 : 404, why ? "denied" : "not_found", why ? why : "there is nothing here", NULL);
        return;
    }

    /* Anyone may load the page itself: it asks to log in. */
    if (kind == HOME || kind == FILE_) {
        send_file(r);
        return;
    }

    /* What a browser asks must come from the page itself: other sites cannot
     * add the header X-Atlas without asking first, and are not allowed to. */
    if (!at_http_from_page(r, at_net_tls(at_master_net()) != NULL)) {
        at_admin_error(r, 403, "denied", "that did not come from this page", NULL);
        return;
    }
    if (kind == SESSION) {
        session_request(r);
        return;
    }

    /* With TLS, someone who has logged in. */
    if (at_net_tls(at_master_net()) && !at_sessions_account(r, account)) {
        at_admin_error(r, 401, "log_in", "Log in first.", NULL);
        return;
    }
    ask(r, at_net_tls(at_master_net()) ? account : LOCAL, 0);
}

/**
 * Handles what another master passes on of what the page asks, if it is
 * that: it has the header Atlas-Account.
 * @param r  the request, at the manager API
 * @return   nonzero if it was that, and has been answered
 */
int at_admin_request(at_http_request *r) {
    const char *why = r->account[0] ? forwarder_may_not(r) : NULL;
    if (!r->account[0]) {
        return 0;
    }
    if (why) {
        at_admin_error(r, 403, "denied", why, NULL);
        return 1;
    }

    /* Only what the leader answers is passed on. */
    if (kind_of(r) != ASK) {
        at_admin_error(r, 403, "denied", "only what the page asks of the leader is passed on", NULL);
        return 1;
    }
    ask(r, r->account, 1);
    return 1;
}
