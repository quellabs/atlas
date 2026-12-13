#include "master/peers/managers.h"

#include "core/util.h"
#include "master/master.h"
#include "master/peers/admins.h"
#include "master/peers/logs.h"
#include "master/peers/watch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Checks whether a name is for the masters' own documents.
 * @param name  the name
 * @return      nonzero if it is
 */
int at_managers_is_reserved(const char *name) {
    return strncmp(name, AT_RESERVED, strlen(AT_RESERVED)) == 0;
}

/**
 * Tells whoever made a claim what became of it: the manager with that epoch,
 * or, for epoch 0, every admin. Admins share an owner; they tell results apart
 * by seq.
 * @param owner   who made it
 * @param epoch   its epoch, or 0 for an admin
 * @param result  what became of it
 */
void at_managers_tell_result(const char *owner, uint64_t epoch, const at_claim_result *result) {
    at_buf b = { 0 };
    if (at_encode_claim_result(&b, result) != AT_OK) {
        at_buf_free(&b);
        return;
    }

    for (const at_link *l = at_peers_first(); l; l = l->next) {
        int theirs = epoch == 0 ? l->role == AT_ROLE_ADMIN
                                : l->role == AT_ROLE_MANAGER && at_peer_epoch(l->peer) == epoch && strcmp(at_peer_id(l->peer), owner) == 0;
        if (!theirs) {
            continue;
        }
        at_peer_send(l->peer, AT_MSG_CLAIM_RESULT, result->seq, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles a claim.
 * @param l      the link of who makes it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_claim(const at_link *l, const at_frame *f, at_arena *arena) {
    at_claim m;
    if (f->len > AT_MAX_RECORD || at_decode_claim(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (l->role == AT_ROLE_ADMIN) {
        at_master_commit(R_CLAIM, AT_ADMIN_OWNER, 0, f->data, f->len);
        return 1;
    }
    at_master_commit(R_CLAIM, at_peer_id(l->peer), at_peer_epoch(l->peer), f->data, f->len);
    return 1;
}

/**
 * Handles the wish to stop a task, or the news that its end was seen. A
 * manager may only send that about its own; an admin has seen nothing.
 * @param l      the link of who sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int about_task(const at_link *l, const at_frame *f, at_arena *arena) {
    at_task_ref m;
    int         admin = l->role == AT_ROLE_ADMIN, seen = f->type == AT_MSG_TASK_SEEN;
    if (at_decode_task_ref(arena, f->data, f->len, &m) != AT_OK || (admin && seen)) {
        return 0;
    }
    if (!admin && strcmp(m.owner, at_peer_id(l->peer)) != 0) {
        return 0;
    }

    if (!seen) {
        at_master_commit(R_TASK_STOP, "", admin ? 0 : at_peer_epoch(l->peer), f->data, f->len);
        return 1;
    }

    /* It is said of every task that has ended, also if nobody asked. */
    const at_cluster_task *t = at_cluster_find_task(at_master_cluster(), m.owner, m.id);
    if (t && t->unseen) {
        at_master_commit(R_TASK_SEEN, "", at_peer_epoch(l->peer), f->data, f->len);
    }
    return 1;
}

/**
 * Handles a message about a document. A manager may only replace its own.
 * @param l      the link of who sent it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_managers_document(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    if (at_managers_is_reserved(m.name) || (l->role != AT_ROLE_ADMIN && strcmp(m.name, at_peer_id(l->peer)) != 0)) {
        return 0;
    }
    if (f->type == AT_MSG_DOCUMENT_GET) {
        at_watch_send_document(l->peer, AT_MSG_DOCUMENT_GET, f->request_id, m.name, at_cluster_document(at_master_cluster(), m.name));
        return 1;
    }

    /* An empty document cannot be stored. */
    if (!m.len) {
        return 0;
    }
    at_log("storing a new document for %s", m.name);
    at_master_commit(R_DOCUMENT, m.name, l->nonce, m.data, m.len);
    return 1;
}

/**
 * Handles an admin's secret for a manager. Nobody can ask for it.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_managers_set_secret(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || at_managers_is_reserved(m.name) || !m.len) {
        return 0;
    }
    at_log("storing a new secret for %s", m.name);
    at_master_commit(R_SECRET, m.name, l->nonce, m.data, m.len);
    return 1;
}

/**
 * Answers an admin's question whether a manager is connected.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_managers_about(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    at_peers_outcome(l, AT_MSG_MANAGER, f->request_id, at_peers_find(AT_ROLE_MANAGER, m.name) != NULL, "");
    return 1;
}

/**
 * Adds a manager to a list, if it is connected or has something in the
 * cluster.
 * @param list  the list, with room for it
 * @param id    its ID
 */
static void add_manager(at_manager_list *list, const char *id) {
    at_manager_info *m    = &list->managers[list->nmanagers];
    int              some = at_cluster_manager(at_master_cluster(), id, m);
    m->connected          = at_peers_find(AT_ROLE_MANAGER, id) != NULL;
    if ((some || m->connected) && list->nmanagers < AT_MAX_MANAGERS) {
        list->nmanagers++;
    }
}

/**
 * Checks whether a list has a manager already.
 * @param list  the list
 * @param id    the manager's ID
 * @return      nonzero if it has
 */
static int has_manager(const at_manager_list *list, const char *id) {
    for (uint32_t k = 0; k < list->nmanagers; k++) {
        if (strcmp(list->managers[k].id, id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Lists the managers for an admin.
 * @param l  the admin's link
 * @param f  the message
 */
void at_managers_list(const at_link *l, const at_frame *f) {
    const at_cluster *c    = at_master_cluster();
    at_manager_list   list = { 0 };
    int               role;
    const char       *id;
    uint64_t          epoch;
    list.managers = at_xcalloc(AT_MAX_MANAGERS + 1, sizeof *list.managers);

    /* All that have ever connected are there; and some only have a text. */
    for (size_t i = 0; at_fence_get(c->fence, i, &role, &id, &epoch); i++) {
        if (role != AT_ROLE_MANAGER) {
            continue;
        }
        add_manager(&list, id);
    }
    for (size_t i = 0; i < c->ndocuments; i++) {
        id = c->documents[i].name;
        if (!has_manager(&list, id) && !at_managers_is_reserved(id)) {
            add_manager(&list, id);
        }
    }

    at_buf b = { 0 };
    if (at_encode_manager_list(&b, &list) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_MANAGERS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(list.managers);
}

/**
 * Handles an admin's wish to remove a manager. Not while it is connected, as it
 * would start everything again.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_managers_remove(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document     m;
    at_manager_info info;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK || at_managers_is_reserved(m.name)) {
        return 0;
    }

    const at_link *there = at_peers_find(AT_ROLE_MANAGER, m.name);
    if (there) {
        char where[64], why[256];
        at_peer_address(there->peer, where, sizeof where);
        snprintf(why, sizeof why, "it is running, at %s, and would start everything again; stop it first, or block it: atlas cert block %s", where, m.name);
        at_peers_outcome(l, AT_MSG_MANAGER_REMOVE, f->request_id, 0, why);
        return 1;
    }

    /* The admins' own claims are not a manager that can be removed. */
    if (strcmp(m.name, AT_ADMIN_OWNER) == 0 || !at_cluster_manager(at_master_cluster(), m.name, &info)) {
        at_peers_outcome(l, AT_MSG_MANAGER_REMOVE, f->request_id, 0, "there is no such manager");
        return 1;
    }

    at_log("removing manager %s", m.name);
    at_master_commit(R_REMOVE, m.name, l->nonce, NULL, 0);
    return 1;
}

/**
 * Handles a message from a manager or an admin. What only an admin may do
 * goes on to peers/admins.c.
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_managers_message(at_link *l, const at_frame *f, at_arena *arena) {
    switch (f->type) {
    case AT_MSG_WATCH:
        at_watch_start(l);
        return 1;

    case AT_MSG_CLAIM:
        return got_claim(l, f, arena);

    case AT_MSG_TASK_STOP:
    case AT_MSG_TASK_SEEN:
        return about_task(l, f, arena);

    case AT_MSG_DOCUMENT_SET:
        return at_managers_document(l, f, arena);

    case AT_MSG_LOGS:
        return at_logs_ask(l, f, arena);

    default:
        return l->role == AT_ROLE_ADMIN && at_admins_message(l, f, arena);
    }
}
