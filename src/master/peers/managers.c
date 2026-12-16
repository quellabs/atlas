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
 * Tells a manager what became of its claim: the instance with that epoch.
 * @param owner   the manager
 * @param epoch   its epoch
 * @param result  what became of it
 */
void at_managers_tell_result(const char *owner, uint64_t epoch, const at_claim_result *result) {
    at_buf b = { 0 };
    if (at_encode_claim_result(&b, result) != AT_OK) {
        at_buf_free(&b);
        return;
    }

    for (const at_link *l = at_peers_first(); l; l = l->next) {
        if (l->role != AT_ROLE_MANAGER || at_link_epoch(l) != epoch || strcmp(at_link_id(l), owner) != 0) {
            continue;
        }
        at_link_send(l, AT_MSG_CLAIM_RESULT, result->seq, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles a claim. Only managers claim: an admin runs a task with
 * AT_MSG_EXECUTE (peers/admins.c).
 * @param l      the link of who makes it
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int got_claim(const at_link *l, const at_frame *f, at_arena *arena) {
    at_claim m;
    if (l->role != AT_ROLE_MANAGER || f->len > AT_MAX_RECORD || at_decode_claim(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }
    at_master_commit(R_CLAIM, at_link_id(l), at_link_epoch(l), f->data, f->len);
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
    if (!admin && strcmp(m.owner, at_link_id(l)) != 0) {
        return 0;
    }

    if (!seen) {
        at_master_commit(R_TASK_STOP, "", admin ? 0 : at_link_epoch(l), f->data, f->len);
        return 1;
    }

    /* It is said of every task that has ended, also if nobody asked. */
    const at_cluster_task *t = at_cluster_find_task(at_master_cluster(), m.owner, m.id);
    if (t && t->unseen) {
        at_master_commit(R_TASK_SEEN, "", at_link_epoch(l), f->data, f->len);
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
    if (at_managers_is_reserved(m.name) || (l->role != AT_ROLE_ADMIN && strcmp(m.name, at_link_id(l)) != 0)) {
        return 0;
    }
    if (f->type == AT_MSG_DOCUMENT_GET) {
        at_watch_send_document(l, AT_MSG_DOCUMENT_GET, f->request_id, m.name, at_cluster_document(at_master_cluster(), m.name));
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
 * Checks whether a manager has ever connected: the fence has its epoch.
 * @param id  its ID
 * @return    nonzero if it has
 */
static int has_connected(const char *id) {
    int         role;
    const char *other;
    uint64_t    epoch;
    for (size_t i = 0; at_fence_get(at_master_cluster()->fence, i, &role, &other, &epoch); i++) {
        if (role == AT_ROLE_MANAGER && strcmp(other, id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Goes through every manager that the cluster knows: all that have ever
 * connected, and those that only have a document or secret, which an admin
 * may store before the manager first runs.
 * @param each  called with each one's ID
 * @param ctx   passed on
 */
void at_managers_each(at_managers_fn *each, void *ctx) {
    const at_cluster *c = at_master_cluster();
    int               role;
    const char       *id;
    uint64_t          epoch;
    for (size_t i = 0; at_fence_get(c->fence, i, &role, &id, &epoch); i++) {
        if (role != AT_ROLE_MANAGER) {
            continue;
        }
        each(id, ctx);
    }

    for (size_t i = 0; i < c->ndocuments; i++) {
        id = c->documents[i].name;
        if (at_managers_is_reserved(id) || has_connected(id)) {
            continue;
        }
        each(id, ctx);
    }
}

/**
 * Adds a manager to a list, if it is connected or has something in the
 * cluster.
 * @param id   its ID
 * @param ctx  the list, with room for it
 */
static void add_manager(const char *id, void *ctx) {
    at_manager_list *list = ctx;
    at_manager_info *m    = &list->managers[list->nmanagers];
    int              some = at_cluster_manager(at_master_cluster(), id, m);
    m->connected          = at_peers_find(AT_ROLE_MANAGER, id) != NULL;
    if ((some || m->connected) && list->nmanagers < AT_MAX_MANAGERS) {
        list->nmanagers++;
    }
}

/**
 * Lists the managers for an admin.
 * @param l  the admin's link
 * @param f  the message
 */
void at_managers_list(const at_link *l, const at_frame *f) {
    at_manager_list list = { 0 };
    list.managers        = at_xcalloc(AT_MAX_MANAGERS + 1, sizeof *list.managers);
    at_managers_each(add_manager, &list);

    at_buf b = { 0 };
    if (at_encode_manager_list(&b, &list) == AT_OK) {
        at_link_send(l, AT_MSG_MANAGERS, f->request_id, &b);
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
        at_link_address(there, where, sizeof where);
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
