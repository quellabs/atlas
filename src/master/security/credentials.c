#include "master/security/credentials.h"

#include "core/util.h"
#include "master/master.h"
#include "master/security/logins.h"
#include "net/seal.h"

#include <stdio.h>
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
 * Tells an admin that their login has been stored, once that is committed.
 * @param nonce  the nonce that the record carries
 */
void at_credentials_stored(uint64_t nonce) {
    at_link *l                              = at_peers_asked(nonce);
    char     message[AT_REGISTRY_MAX + 128] = "";
    at_arena arena                          = { 0 };
    at_login m;
    if (!l) {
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
    at_buf   b     = { 0 };
    at_login m;
    if (!at_logins_key() && at_logins_make_key()) {
        at_credentials_send_keys();
    }

    int ok = at_decode_login(&arena, l->admin.login.data, l->admin.login.len, &m) == AT_OK;
    ok     = ok && at_logins_change(at_cluster_document(at_master_cluster(), AT_LOGINS_DOCUMENT), &m, &b);
    if (ok) {
        at_log("storing the login for %s", m.registry);
        at_master_commit(R_DOCUMENT, AT_LOGINS_DOCUMENT, l->nonce, b.data, b.len);
    } else {
        answer_login(l, 0, "the master cannot encrypt it");
    }
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Lets a worker check the login that an admin wants stored.
 * @param l  the admin's link
 * @return   nonzero if there is a worker that does
 */
static int check_login(at_link *l) {
    for (const at_link *w = at_peers_first(); w; w = w->next) {
        if (w->role != AT_ROLE_WORKER || !w->worker.reported || !at_peers_accepted(w)) {
            continue;
        }
        snprintf(l->admin.login_node, sizeof l->admin.login_node, "%s", at_peer_id(w->peer));
        at_peer_send(w->peer, AT_MSG_LOGIN_CHECK, l->nonce, &l->admin.login);
        return 1;
    }
    return 0;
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
    int                same = strcmp(have.username, m->username) == 0 && strcmp(have.password, m->password) == 0;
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
    if (!*m.username || !check_login(l)) {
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
 * Gives a worker the login for the image of one of its tasks. It gets no more
 * than it needs: for a task on another node, an empty one.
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
    at_buf   b     = { 0 };
    if (at_encode_login(&b, &login) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_LOGIN, f->request_id, &b);
    }
    at_buf_free(&b);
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
