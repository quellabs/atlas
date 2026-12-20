#include "master/peers/admins.h"

#include "core/util.h"
#include "master/master.h"
#include "master/members/members.h"
#include "master/peers/managers.h"
#include "master/recovery/joining.h"
#include "master/recovery/recover.h"
#include "master/security/accounts.h"
#include "master/security/blocks.h"
#include "master/security/credentials.h"

/**
 * Handles a request to forget a machine that is gone: only while its worker is
 * not connected. See docs/setup.md.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int remove_node(const at_link *l, const at_frame *f, at_arena *arena) {
    at_document m;
    if (at_decode_document(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const at_node *n = at_cluster_node(at_master_cluster(), m.name);
    if (!n || n->status == AT_NODE_REMOVED) {
        at_peers_outcome(l, AT_MSG_NODE_REMOVE, f->request_id, 0, "there is no such node");
        return 1;
    }
    if (n->status == AT_NODE_UP || at_peers_worker(m.name)) {
        at_peers_outcome(l, AT_MSG_NODE_REMOVE, f->request_id, 0, "its worker is connected; stop it first, or block it: atlas cert block NODE");
        return 1;
    }

    at_log("removing node %s", m.name);
    at_master_commit(R_NODE_REMOVE, m.name, l->nonce, NULL, 0);
    return 1;
}

/**
 * Handles a task that a person runs: its claim is recorded as any manager's,
 * for the owner AT_ADMIN_OWNER, which is not fenced. The record carries the
 * link's nonce, so that only this admin is told what became of it.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int execute(const at_link *l, const at_frame *f, at_arena *arena) {
    at_execute m;
    if (f->len > AT_MAX_RECORD || at_decode_execute(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    at_claim claim = { m.seq, &m.placement, NULL, 1, 0 };
    at_buf   b     = { 0 };
    int      ok    = at_encode_claim(&b, &claim) == AT_OK && b.len <= AT_MAX_RECORD;
    if (ok) {
        at_master_commit(R_CLAIM, AT_ADMIN_OWNER, l->nonce, b.data, b.len);
    }
    at_buf_free(&b);
    return ok;
}

/**
 * Tells the admin that ran a task what became of its claim, if it is
 * connected to us.
 * @param nonce   the nonce that the record carries: its link's
 * @param result  what became of it
 */
void at_admins_tell_executed(uint64_t nonce, const at_claim_result *result) {
    const at_link *l = at_peers_asked(nonce);
    at_buf         b = { 0 };
    if (!l || l->role != AT_ROLE_ADMIN) {
        return;
    }
    if (at_encode_claim_result(&b, result) == AT_OK) {
        at_link_send(l, AT_MSG_EXECUTE_RESULT, result->seq, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles an admin's message about the masters or anything else that only an
 * admin asks.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_admins_message(at_link *l, const at_frame *f, at_arena *arena) {
    switch (f->type) {
    case AT_MSG_MASTERS:
        at_members_list(l, f);
        return 1;

    case AT_MSG_EXECUTE:
        return execute(l, f, arena);

    case AT_MSG_MASTER_REMOVE:
        return at_members_remove(l, f, arena);

    case AT_MSG_DOCUMENT_GET:
        return at_managers_document(l, f, arena);

    case AT_MSG_MANAGER:
        return at_managers_about(l, f, arena);

    case AT_MSG_MANAGERS:
        at_managers_list(l, f);
        return 1;

    case AT_MSG_MANAGER_REMOVE:
        return at_managers_remove(l, f, arena);

    case AT_MSG_BLOCK:
        return at_blocks_add(l, f, arena);

    case AT_MSG_BLOCKS:
        at_blocks_list(l, f);
        return 1;

    case AT_MSG_NODE_REMOVE:
        return remove_node(l, f, arena);

    case AT_MSG_NODE_CONTAINERS:
        return at_joining_containers(l, f, arena);

    case AT_MSG_NODE_TRUST:
        return at_joining_trust(l, f, arena);

    case AT_MSG_LOGIN_SET:
        return at_credentials_set(l, f, arena);

    case AT_MSG_ACCOUNT_SET:
        return at_accounts_set(l, f, arena);

    case AT_MSG_ACCOUNTS:
        at_accounts_list(l, f);
        return 1;

    case AT_MSG_CENSUS:
        at_recover_census(l, f);
        return 1;

    case AT_MSG_RECOVER:
        return at_recover_start(l, f, arena);

    case AT_MSG_RECOVERED:
        at_recover_end(l, f);
        return 1;

    default:
        return 0;
    }
}
