#include "master/security/credentials.h"

#include "core/util.h"
#include "master/master.h"
#include "master/security/logins.h"
#include "master/security/passwords.h"
#include "net/seal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Gives the key of the logins to another master. This happens before it gets
 * the logins themselves, so a master that has those can read them.
 * @param l  the master's link
 */
void at_credentials_send_key(const at_link *l) {
    at_buf b = { 0 };
    if (at_logins_key() && l->role == AT_ROLE_MASTER && at_peers_accepted(l)) {
        at_buf_add(&b, at_logins_key(), AT_SEAL_KEY);
        at_peer_send(l->peer, AT_MSG_KEY, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Gives the key of the logins to all other masters.
 */
void at_credentials_send_keys(void) {
    for (const at_link *l = at_peers_first(); l; l = l->next) {
        at_credentials_send_key(l);
    }
}

/**
 * Answers an admin who wants a login stored, and forgets that login.
 * @param l        the admin's link
 * @param ok       whether it is stored
 * @param message  what to tell them, or ""
 */
static void answer_login(at_link *l, int ok, const char *message) {
    at_master_result m = { (uint8_t)ok, message };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOGIN_SET, l->admin.login_request, &b);
    }
    at_buf_free(&b);
    at_buf_free(&l->admin.login);
    l->admin.login_node[0] = '\0';
}

/**
 * Tells an admin whether their login has been stored, once that is committed.
 * @param nonce  the nonce that the record carries
 * @param ok     zero if the logins had changed in the meantime
 */
void at_credentials_stored(uint64_t nonce, int ok) {
    at_link *l                              = at_peers_asked(nonce);
    char     message[AT_REGISTRY_MAX + 128] = "";
    at_arena arena                          = { 0 };
    at_login m;
    if (!l) {
        return;
    }

    if (!ok) {
        answer_login(l, 0, "the logins were changed at the same time; try again");
        return;
    }

    /* Without a worker, nobody checked the password. */
    if (at_decode_login(&arena, l->admin.login.data, l->admin.login.len, &m) == AT_OK) {
        const char *what = *m.username ? "Logged in to" : "Logged out of";
        const char *but  = *m.username && !l->admin.login_node[0] ? " No machine was there to check the password." : "";
        snprintf(message, sizeof message, "%s %s.%s", what, m.registry, but);
    }
    at_arena_free(&arena);
    answer_login(l, 1, message);
}

/**
 * Encrypts the login that an admin wants stored, and stores it. The first
 * login makes the key, which the other masters get first.
 * @param l  the admin's link
 */
static void store_login(at_link *l) {
    at_arena arena = { 0 };
    at_buf   b = { 0 }, sealed = { 0 };
    at_login m;
    if (!at_logins_key() && at_logins_make_key()) {
        at_credentials_send_keys();
    }

    /* R_DOCUMENT_IF, made from the logins as they are: of two changes made
     * from the same logins, the second would drop the first. */
    const at_stored_document *d = at_cluster_document(at_master_cluster(), AT_LOGINS_DOCUMENT);
    char                      base[17];
    at_text_hash(d ? d->data : NULL, d ? d->len : 0, base);
    at_buf_add(&b, base, 16);

    int ok = at_decode_login(&arena, l->admin.login.data, l->admin.login.len, &m) == AT_OK && at_logins_change(d, &m, &sealed);

    if (ok) {
        at_buf_add(&b, sealed.data, sealed.len);
        at_log("storing the login for %s", m.registry);
        at_master_commit(R_DOCUMENT_IF, AT_LOGINS_DOCUMENT, l->nonce, b.data, b.len);
    } else {
        answer_login(l, 0, "the master cannot encrypt it");
    }

    at_buf_free(&sealed);
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Lets a worker check a login that an admin wants stored.
 * @param l      the admin's link
 * @param login  the encoded login that the worker tries: a username and a
 *               password
 * @return       nonzero if there is a worker that does
 */
static int check_login(at_link *l, const at_buf *login) {
    for (const at_link *w = at_peers_first(); w; w = w->next) {
        if (w->role != AT_ROLE_WORKER || !w->worker.reported || !at_peers_accepted(w)) {
            continue;
        }
        snprintf(l->admin.login_node, sizeof l->admin.login_node, "%s", at_peer_id(w->peer));
        at_peer_send(w->peer, AT_MSG_LOGIN_CHECK, l->nonce, login);
        return 1;
    }
    return 0;
}

/**
 * Called with the password that a key got, for an admin who wants the key
 * stored: a worker tries the password, if one is connected.
 * @param login  the password, or NULL
 * @param why    why there is none
 * @param ctx    the admin's link's nonce
 */
static void on_key_tried(const at_login *login, const char *why, void *ctx) {
    at_link *l = at_peers_asked((uint64_t)(uintptr_t)ctx);
    at_buf   b = { 0 };
    if (!l || !l->admin.login.len) {
        return;
    }
    if (!login) {
        answer_login(l, 0, why);
        return;
    }

    if (at_encode_login(&b, login) != AT_OK || !check_login(l, &b)) {
        store_login(l);
    }
    at_buf_free(&b);
}

/**
 * Checks whether a login is stored already; or, for one to be removed, whether
 * it is not.
 * @param m  the login
 * @return   nonzero if so
 */
static int has_login(const at_login *m) {
    struct yyjson_doc *all  = at_logins_open(at_cluster_document(at_master_cluster(), AT_LOGINS_DOCUMENT));
    at_login           have = at_logins_find(all, m->registry);
    int                same = strcmp(have.username, m->username) == 0 && strcmp(have.password, m->password) == 0 && have.kind == m->kind;
    at_logins_close(all);
    return same;
}

/**
 * Handles an admin's login for a registry, or the wish to remove it. A login
 * is checked by a worker first, if one is connected; one to be removed is not.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_credentials_set(at_link *l, const at_frame *f, at_arena *arena) {
    at_login m;
    if (l->admin.login.len || at_decode_login(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    l->admin.login_request = f->request_id;
    at_buf_add(&l->admin.login, f->data, f->len);

    if (has_login(&m)) {
        answer_login(l, 1, "");
        return 1;
    }

    /* A key gets a password first, which is what a worker tries. */
    if (*m.username && m.kind == AT_LOGIN_AWS) {
        at_passwords_get(&m, on_key_tried, (void *)(uintptr_t)l->nonce);
        return 1;
    }
    if (!*m.username || !check_login(l, &l->admin.login)) {
        store_login(l);
    }
    return 1;
}

/**
 * Handles a worker's answer whether a login works.
 * @param node   the worker's node
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_credentials_checked(const char *node, const at_frame *f, at_arena *arena) {
    at_master_result m;
    if (at_decode_master_result(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    /* The admin who waits has the nonce that the worker answers to. */
    at_link *l = at_peers_asked(f->request_id);
    if (!l || strcmp(l->admin.login_node, node) != 0) {
        return 1;
    }
    if (m.ok) {
        store_login(l);
        return 1;
    }
    answer_login(l, 0, m.message);
    return 1;
}

/**
 * Sends a worker a login, for the request it made.
 * @param l        the worker's link
 * @param request  the request
 * @param login    the login
 */
static void send_login(const at_link *l, uint64_t request, const at_login *login) {
    at_buf b = { 0 };
    if (at_encode_login(&b, login) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOGIN, request, &b);
    }
    at_buf_free(&b);
}

/* A worker that waits for the password that a key gets. */
typedef struct {
    uint64_t nonce; /* of its link */
    uint64_t request;
    char     registry[AT_REGISTRY_MAX + 1];
} waiting_worker;

/**
 * Gives a worker the password that a key got, if it is still there. Without
 * one it gets none, and Docker says that the registry refused.
 * @param login  the password, or NULL
 * @param why    why there is none
 * @param ctx    the waiting_worker, which is freed
 */
static void on_password(const at_login *login, const char *why, void *ctx) {
    waiting_worker *w     = ctx;
    const at_link  *l     = at_peers_asked(w->nonce);
    at_login        empty = { w->registry, "", "", AT_LOGIN_PASSWORD };
    (void)why; /* at_passwords_get has said it */
    if (l) {
        send_login(l, w->request, login ? login : &empty);
    }
    free(w);
}

/**
 * Gives a worker the login for the image of one of its tasks. It gets no more
 * than it needs: for a task on another node, an empty one. For a key, it gets
 * the password that the key gets.
 * @param l      the worker's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_credentials_give(const at_link *l, const at_frame *f, at_arena *arena) {
    at_task_ref m;
    char        registry[AT_REGISTRY_MAX + 1] = "docker.io";
    if (at_decode_task_ref(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const at_cluster_task *t   = at_cluster_find_task(at_master_cluster(), m.owner, m.id);
    struct yyjson_doc     *all = NULL;
    if (t && strcmp(t->node->id, at_peer_id(l->peer)) == 0) {
        at_image_registry(t->spec.task.image, registry);
        all = at_logins_open(at_cluster_document(at_master_cluster(), AT_LOGINS_DOCUMENT));
    }

    at_login login = at_logins_find(all, registry);
    if (*login.username && login.kind == AT_LOGIN_AWS) {
        waiting_worker *w = at_xcalloc(1, sizeof *w);
        *w                = (waiting_worker){ l->nonce, f->request_id, "" };
        snprintf(w->registry, sizeof w->registry, "%s", registry);
        at_passwords_get(&login, on_password, w);
        at_logins_close(all);
        return 1;
    }

    send_login(l, f->request_id, &login);
    at_logins_close(all);
    return 1;
}

/**
 * Tells admins whose login was being checked by a worker that has gone.
 * @param node  its node
 */
void at_credentials_worker_gone(const char *node) {
    for (at_link *l = at_peers_first(); l && !at_master_stopping(); l = l->next) {
        if (strcmp(l->admin.login_node, node) != 0) {
            continue;
        }
        answer_login(l, 0, "the machine that was checking it has gone; try again");
    }
}
