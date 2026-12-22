#include "master/state/apply.h"

#include "core/util.h"
#include "master/api/documents.h"
#include "master/master.h"
#include "master/peers/admins.h"
#include "master/peers/managers.h"
#include "master/peers/peers.h"
#include "master/peers/statuses.h"
#include "master/peers/watch.h"
#include "master/peers/workers.h"
#include "master/recovery/recover.h"
#include "master/security/accounts.h"
#include "master/security/blocks.h"
#include "master/security/credentials.h"

#include <stdio.h>
#include <string.h>

/**
 * Notes that a node is down from now on, if there is such a node: it is lost
 * if it stays down too long.
 * @param id  the node's ID
 */
static void down_from_now(const char *id) {
    at_node *n = at_cluster_node(at_master_cluster(), id);
    if (n) {
        n->down_since = at_master_now();
    }
}

/**
 * Applies R_ADMIT: lets a peer in, or refuses it. The peer is the one whose
 * nonce the record carries, if it is connected to us and still waits.
 * @param r  the record
 */
static void apply_admit(const at_record *r) {
    uint64_t nonce, granted = 0;
    if (r->len != 9) {
        return;
    }
    memcpy(&nonce, r->data + 1, sizeof nonce);
    int      result = at_fence_admit(at_master_cluster()->fence, r->data[0], r->id, r->num, &granted);
    at_link *l      = at_peers_asked(nonce);
    if (!l || at_peers_accepted(l)) {
        return;
    }

    if (result == AT_ERR_FENCED) {
        at_log("refused %s: a newer instance has taken over", r->id);
        at_link_reject(l, AT_REJECT_FENCED, NULL, "a newer instance has taken over");
        return;
    }
    if (result != AT_OK) {
        at_link_reject(l, AT_REJECT_DENIED, NULL, "cannot be admitted");
        return;
    }

    if (!at_peers_admitted(l, granted)) {
        return;
    }
    at_log("%s %s connected, epoch %llu", l->role == AT_ROLE_WORKER ? "worker" : "manager", r->id, (unsigned long long)granted);
    if (l->role == AT_ROLE_MANAGER) {
        at_watch_manager(r->id);
    }
}

/**
 * Tells the worker of a node that has come up what to do with its tasks: it
 * starts those that it should run and does not, and stops those that are to
 * stop. Both are harmless if it already did.
 * @param node  the node
 */
static void resume_tasks(const char *node) {
    const at_cluster *c = at_master_cluster();
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        if (strcmp(t->node->id, node) != 0 || at_task_final(t->state)) {
            continue;
        }

        if (t->state != AT_TASK_RUNNING) {
            at_workers_start(t);
        }
        if (t->stop) {
            at_workers_stop(t);
        }
    }
}

/**
 * Applies R_NODE_UP: a worker has connected and reported.
 * @param r  the record
 */
static void apply_node_up(const at_record *r) {
    at_arena       arena = { 0 };
    at_node_report report;
    if (at_decode_node_report(&arena, r->data, r->len, &report) != AT_OK) {
        at_arena_free(&arena);
        return;
    }

    at_cluster_node_up(at_master_cluster(), r->id, &report);
    at_workers_joined(r->id);
    for (uint32_t i = 0; i < report.ntasks; i++) {
        at_workers_answer(r->id, &report.tasks[i]);
    }
    resume_tasks(r->id);
    at_arena_free(&arena);
}

/**
 * Applies R_ADOPT: a worker has a task, and we have lost all that we knew.
 * @param r  the record
 */
static void apply_adopt(const at_record *r) {
    at_arena arena = { 0 };
    at_adopt m;
    if (at_decode_adopt(&arena, r->data, r->len, &m) == AT_OK) {
        at_cluster_adopt(at_master_cluster(), r->id, &m);

        /* A node that is down is lost once it has been down too long. */
        const at_node *n = at_cluster_node(at_master_cluster(), r->id);
        if (n && n->status == AT_NODE_DOWN) {
            down_from_now(r->id);
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_NODE_UNVERIFIED: a worker cannot show where its containers come
 * from, after a recovery. Its node waits for an admin.
 * @param r  the record
 */
static void apply_unverified(const at_record *r) {
    at_arena       arena = { 0 };
    at_node_report report;
    if (at_decode_node_report(&arena, r->data, r->len, &report) == AT_OK) {
        at_cluster_node_unverified(at_master_cluster(), r->id, &report);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TRUST: an admin trusts an unverified node, and tells that admin.
 * @param r  the record
 */
static void apply_trust(const at_record *r) {
    char by[AT_ID_MAX + 1] = "";
    if (r->len <= AT_ID_MAX) {
        memcpy(by, r->data, r->len);
        by[r->len] = 0;
    }
    at_cluster_trust(at_master_cluster(), r->id, by);
    at_log("%s trusts node %s: its containers are taken over without proof", by, r->id);
    at_peers_tell_asker(r->num, AT_MSG_NODE_TRUST, 1, "");
}

/**
 * Applies R_TASK_STATUS: a worker reported on a task.
 * @param r  the record
 */
static void apply_status(const at_record *r) {
    at_arena       arena = { 0 };
    at_task_status s;
    if (at_decode_task_status(&arena, r->data, r->len, &s) == AT_OK) {
        at_cluster_task_status(at_master_cluster(), r->id, &s);
        at_workers_answer(r->id, &s);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_CLAIM: decides on it, tells the manager, and starts the tasks.
 * @param r  the record
 */
static void apply_claim(const at_record *r) {
    at_cluster     *c     = at_master_cluster();
    at_arena        arena = { 0 };
    at_claim        claim;
    at_claim_result result;
    if (at_decode_claim(&arena, r->data, r->len, &claim) != AT_OK) {
        at_arena_free(&arena);
        return;
    }

    /* A task that a person runs is not fenced, and nobody says that its end
     * was seen; the record carries the nonce of the admin that is told. */
    int person = strcmp(r->id, AT_ADMIN_OWNER) == 0;
    at_cluster_claim(c, r->id, person ? 0 : r->num, &claim, !person, &result);
    if (person) {
        at_admins_tell_executed(r->num, &result);
    } else {
        at_managers_tell_result(r->id, r->num, &result);
    }

    for (uint32_t i = 0; result.code == AT_CLAIM_ACCEPTED && i < claim.nplacements; i++) {
        const at_cluster_task *t = at_cluster_find_task(c, r->id, claim.placements[i].task.id);
        if (t && t->state == AT_TASK_CLAIMED) {
            at_workers_start(t);
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_STOP: a manager wants a task stopped.
 * @param r  the record
 */
static void apply_stop(const at_record *r) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, r->data, r->len, &m) == AT_OK) {
        const at_cluster_task *t = at_cluster_task_stop(at_master_cluster(), r->num, &m);
        if (t) {
            at_workers_stop(t);
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_SEEN: a manager knows how a task has ended.
 * @param r  the record
 */
static void apply_seen(const at_record *r) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, r->data, r->len, &m) == AT_OK) {
        at_cluster_task_seen(at_master_cluster(), r->num, &m);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_DOCUMENT: stores it, and tells whoever sent it and the manager it
 * is for. The logins for registries and the accounts of the web page are
 * documents too, but come as R_DOCUMENT_IF.
 * @param r  the record
 */
static void apply_document(const at_record *r) {
    at_cluster_set_document(at_master_cluster(), r->id, r->data, r->len);
    const at_link *l     = at_peers_asked(r->num);
    at_buf         empty = { 0 };
    if (l) {
        at_link_send(l, AT_MSG_DOCUMENT_SET, 0, &empty);
    }
    at_watch_document_changed(r->id);
}

/**
 * Applies R_DOCUMENT_IF: stores the document only if the one there has the
 * hash that it was made from, and tells who asked: the web page, or an admin
 * who changed the logins for registries or the accounts of the web page.
 * @param r  the record
 */
static void apply_document_if(const at_record *r) {
    const at_stored_document *d = at_cluster_document(at_master_cluster(), r->id);
    char                      now[17];
    at_text_hash(d ? d->data : NULL, d ? d->len : 0, now);
    int ok = r->len > 16 && memcmp(r->data, now, 16) == 0;
    if (ok) {
        at_cluster_set_document(at_master_cluster(), r->id, (const uint8_t *)r->data + 16, r->len - 16);
        at_text_hash((const uint8_t *)r->data + 16, r->len - 16, now);
    }

    /* These are the cluster's own: no manager watches them. */
    if (strcmp(r->id, AT_LOGINS_DOCUMENT) == 0) {
        at_credentials_stored(r->num, ok);
        return;
    }
    if (strcmp(r->id, AT_ACCOUNTS_DOCUMENT) == 0) {
        at_accounts_stored(r->num, ok);
        return;
    }

    at_documents_stored(r->num, ok, now);
    if (ok) {
        at_watch_document_changed(r->id);
    }
}

/**
 * Applies R_REMOVE: removes a manager, stops its tasks, and tells whoever
 * wanted that.
 * @param r  the record
 */
static void apply_remove(const at_record *r) {
    at_cluster *c           = at_master_cluster();
    char        message[64] = "";
    size_t      n           = at_cluster_remove_manager(c, r->id);
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        if (strcmp(t->spec.owner, r->id) == 0 && !at_task_final(t->state)) {
            at_workers_stop(t);
        }
    }

    if (n) {
        snprintf(message, sizeof message, n == 1 ? "its task is being stopped" : "its %zu tasks are being stopped", n);
    }
    at_peers_tell_asker(r->num, AT_MSG_MANAGER_REMOVE, 1, message);
    at_statuses_forget(r->id);
    at_watch_manager(r->id);
}

/**
 * Applies R_NODE_REMOVE: forgets a machine that is gone, and tells whoever
 * wanted that.
 * @param r  the record
 */
static void apply_remove_node(const at_record *r) {
    int removed = at_cluster_remove_node(at_master_cluster(), r->id);
    at_peers_tell_asker(r->num, AT_MSG_NODE_REMOVE, removed, removed ? "" : "its worker has connected again");
}

/**
 * Applies R_VERSION. The version never goes down: an old record may come late.
 * What is in an older version is not kept: a later program may not be able to
 * read it.
 * @param r  the record
 */
static void apply_version(const at_record *r) {
    if (r->num <= (uint64_t)at_master_cluster()->version) {
        return;
    }
    at_cluster_set_version(at_master_cluster(), r->num);
    if (at_master_replica()) {
        at_replica_compact(at_master_replica());
    }
}

/**
 * Applies a record about a node.
 * @param r  the record
 * @return   nonzero if it was one
 */
static int apply_node(const at_record *r) {
    switch (r->type) {
    case R_NODE_UP:
        apply_node_up(r);
        return 1;

    case R_ADOPT:
        apply_adopt(r);
        return 1;

    case R_NODE_UNVERIFIED:
        apply_unverified(r);
        return 1;

    case R_TRUST:
        apply_trust(r);
        return 1;

    case R_NODE_DOWN:
        at_cluster_node_down(at_master_cluster(), r->id);
        down_from_now(r->id);
        return 1;

    case R_NODE_LOST:
        at_cluster_node_lost(at_master_cluster(), r->id);
        return 1;

    case R_NODE_REMOVE:
        apply_remove_node(r);
        return 1;

    case R_TASK_STATUS:
        apply_status(r);
        return 1;

    default:
        return 0;
    }
}

/**
 * Applies a record about managers, admins or the masters.
 * @param r  the record
 * @return   nonzero if it was one
 */
static int apply_other(const at_record *r) {
    switch (r->type) {
    case R_ADMIT:
        apply_admit(r);
        return 1;

    case R_CLAIM:
        apply_claim(r);
        return 1;

    case R_TASK_STOP:
        apply_stop(r);
        return 1;

    case R_TASK_SEEN:
        apply_seen(r);
        return 1;

    case R_DOCUMENT:
        apply_document(r);
        return 1;
    case R_DOCUMENT_IF:
        apply_document_if(r);
        return 1;

    case R_REMOVE:
        apply_remove(r);
        return 1;

    case R_BLOCK:
        at_blocks_apply(r);
        return 1;

    case R_VERSION:
        apply_version(r);
        return 1;

    case R_RECOVERY:
        at_recover_apply(r);
        return 1;

    case R_RECOVERED:
        at_recover_applied(r);
        return 1;

    default:
        return 0;
    }
}

/**
 * Applies a record that has been committed. Also runs for old records, after
 * a start.
 * @param r    the record
 * @param ctx  not used
 */
void at_apply_commit(const at_record *r, void *ctx) {
    (void)ctx;
    at_master_cluster()->revision++;
    if (!apply_node(r) && !apply_other(r)) {
        at_die("unknown journal record %d", r->type);
    }
}

/**
 * Checks whether we can read the records after an old one.
 * @param r    the record
 * @param ctx  not used
 */
void at_apply_check(const at_record *r, void *ctx) {
    (void)ctx;
    if (r->type == R_VERSION || r->type == R_RECOVERY) {
        at_cluster_check_version(r->num);
    }
}

/**
 * Saves a part of a snapshot.
 * @param kind  an at_saved_kind
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 * @param ctx   the buffer
 */
static void save_record(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    at_record r = { (uint16_t)(R_SAVED + kind), num, id, data, len };
    at_record_write(ctx, &r);
}

/**
 * Saves the cluster state.
 * @param out  the buffer to add it to
 * @param ctx  not used
 */
void at_apply_save(at_buf *out, void *ctx) {
    (void)ctx;
    at_cluster_save(at_master_cluster(), save_record, out);
}

/**
 * Replaces the cluster state by a saved one. Its nodes are down from now on,
 * and who has been blocked in it is shut out.
 * @param data  a saved one
 * @param len   its length
 * @param ctx   not used
 */
void at_apply_restore(const uint8_t *data, size_t len, void *ctx) {
    (void)ctx;
    at_record r;
    char      id[AT_RECORD_ID_MAX + 1];
    at_master_new_cluster();

    /* Every record is a part of the snapshot. */
    while (len) {
        if (!at_record_read(&data, &len, &r, id) || r.type < R_SAVED) {
            at_die("the saved state is not valid");
        }
        if (!at_cluster_load(at_master_cluster(), r.type - R_SAVED, r.id, r.num, r.data, r.len)) {
            at_die("the saved state is not valid");
        }
        down_from_now(r.id);
    }
    at_peers_disconnect_blocked();
}
