#include "master/security/blocks.h"

#include "core/util.h"
#include "master/master.h"
#include "master/members/members.h"
#include "master/peers/watch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t blocking; /* the nonce of who blocks a certificate, until that is committed */

/**
 * Checks whether a block is on its way: one at a time, as each changes who
 * counts as a master.
 * @return  nonzero if one is
 */
int at_blocks_pending(void) {
    return blocking != 0;
}

/**
 * Forgets the block that was on its way: we do not know what happens to it
 * while we do not lead.
 */
void at_blocks_reset(void) {
    blocking = 0;
}

/**
 * Encodes the blocks that workers keep.
 * @param b  set to them
 * @return   nonzero on success
 */
static int encode_block_set(at_buf *b) {
    at_arena     arena = { 0 };
    at_block_set s;
    at_cluster_block_set(at_master_cluster(), &arena, &s);
    int ok = at_encode_block_set(b, &s) == AT_OK;
    free(s.blocks);
    free(s.certs);
    at_arena_free(&arena);
    return ok;
}

/**
 * Gives workers the blocks to keep, in case all masters are lost: one that was
 * just accepted, or all of them once a block is added.
 * @param only  the worker's link, or NULL for all
 */
void at_blocks_send(const at_link *only) {
    at_buf b = { 0 };
    if (!encode_block_set(&b)) {
        return;
    }
    for (const at_link *l = at_peers_first(); l; l = l->next) {
        if (l->role != AT_ROLE_WORKER || (only ? l != only : !at_peers_accepted(l))) {
            continue;
        }
        at_peer_send(l->peer, AT_MSG_BLOCK_SET, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Checks whether workers could still keep the blocks with one more.
 * @param m  the new block, with its certificate
 * @return   nonzero if they could
 */
int at_blocks_fit(const at_block_set *m) {
    at_arena     arena = { 0 };
    at_block_set s;
    at_cluster_block_set(at_master_cluster(), &arena, &s);
    s.blocks              = at_xrealloc(s.blocks, (s.nblocks + 1) * sizeof *s.blocks);
    s.certs               = at_xrealloc(s.certs, (s.ncerts + 1) * sizeof *s.certs);
    s.blocks[s.nblocks++] = m->blocks[0];
    s.certs[s.ncerts++]   = m->certs[0];

    int fits = at_block_set_fits(&s);
    free(s.blocks);
    free(s.certs);
    at_arena_free(&arena);
    return fits;
}

/**
 * Records one block that a worker brought late, if it is valid and newer than
 * what we have for its ID, as a block that an admin makes now.
 * @param node  the worker's node
 * @param set   what it brought
 * @param b     one block of that
 */
void at_blocks_take_late(const char *node, const at_block_set *set, const at_block *b) {
    const at_net          *net  = at_master_net();
    const at_cert         *cert = at_block_cert(set, b);
    const at_stored_block *last = at_cluster_find_block(at_master_cluster(), b->id);
    at_signer              who;
    if (!at_block_check(at_net_tls(net), at_net_cluster(net), b, cert, &who) || !at_block_in_time(b, &who, (uint64_t)time(NULL))) {
        return;
    }
    if ((last && last->at >= b->at) || at_cluster_is_blocked(at_master_cluster(), who.id, who.made)) {
        return;
    }

    at_block_set one = { (at_block *)(uintptr_t)b, 1, (at_cert *)(uintptr_t)cert, 1 };
    at_buf       e   = { 0 };
    if (at_blocks_fit(&one) && at_encode_block_set(&e, &one) == AT_OK) {
        at_log("node %s brought a block that the recovery did not have: %s %s by %s", node, b->blocked ? "blocking" : "unblocking", b->id, who.id);
        at_master_commit(R_BLOCK, "", 0, e.data, e.len);
    }
    at_buf_free(&e);
}

/**
 * Checks the time up to which a block blocks. The admin's program worked it
 * out, and signed it: it is checked here, not changed.
 * @param b    the block
 * @param who  the admin who signed it
 * @param now  our time
 * @return     NULL, or why it cannot be done
 */
static const char *check_until(const at_block *b, const at_signer *who, uint64_t now) {
    const at_stored_block *last = at_cluster_find_block(at_master_cluster(), b->id);
    int                    self = strcmp(b->id, who->id) == 0; /* then it ends before the certificate in use */
    if (b->until > now + AT_CLOCK_MAX || (!self && b->until + AT_CLOCK_MAX < now)) {
        return "your clock and that of the leading master differ by more than an hour";
    }
    if (last && b->until < last->until) {
        return "it was blocked up to a later time already; is your clock behind?";
    }

    /* Whoever does it does not shut themselves out. */
    if (self && (b->until >= who->made || (last && last->until >= who->made))) {
        return "that would block the certificate that you use now; make a new one first";
    }
    if (!last && at_cluster_count_blocks(at_master_cluster()) >= AT_MAX_BLOCKS) {
        return "there are too many already";
    }
    return at_members_needed(b->id, 0);
}

/**
 * Checks a block that an admin signed: by an admin of this cluster whose
 * certificate is valid and not blocked, now, and whose clock is about ours.
 * @param m    the block, with the admin's certificate
 * @param who  set to the admin
 * @return     NULL, or why it cannot be done
 */
static const char *check_new_block(const at_block_set *m, at_signer *who) {
    const at_net *net = at_master_net();
    uint64_t      now = (uint64_t)time(NULL);
    if (!at_net_tls(net)) {
        return "this cluster has no certificates";
    }
    if (m->nblocks != 1 || m->ncerts != 1 || !at_block_check(at_net_tls(net), at_net_cluster(net), &m->blocks[0], &m->certs[0], who)) {
        return "it is not signed with the key of an admin of this cluster";
    }
    if (!at_tls_signer_valid(who, now) || at_cluster_is_blocked(at_master_cluster(), who->id, who->made)) {
        return "the certificate that signed it is not valid now (it has expired, or is not valid yet), or is blocked";
    }

    const at_block *b = &m->blocks[0];
    if (b->at > now + AT_CLOCK_MAX || b->at + AT_CLOCK_MAX < now) {
        return "your clock and that of the leading master differ by more than an hour";
    }
    if (!at_blocks_fit(m)) {
        return "workers could not keep that many blocks";
    }
    return b->blocked ? check_until(b, who, now) : NULL;
}

/**
 * Handles an admin's wish to block certificates, or to undo that, which they
 * signed.
 * @param l      the admin's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
int at_blocks_add(const at_link *l, const at_frame *f, at_arena *arena) {
    at_block_set m;
    at_signer    who;
    if (at_decode_block_set(arena, f->data, f->len, &m) != AT_OK) {
        return 0;
    }

    const char *error = check_new_block(&m, &who);
    if (error) {
        at_peers_outcome(l, AT_MSG_BLOCK, f->request_id, 0, error);
        return 1;
    }

    /* Or this is asked again, as the answer was lost. */
    if (!m.blocks[0].blocked && !at_cluster_is_blocked(at_master_cluster(), m.blocks[0].id, 0)) {
        at_peers_outcome(l, AT_MSG_BLOCK, f->request_id, 1, "it was not blocked");
        return 1;
    }
    blocking = l->nonce;
    at_master_commit(R_BLOCK, "", l->nonce, f->data, f->len);
    return 1;
}

/**
 * Lists the blocked certificates for an admin.
 * @param l  the admin's link
 * @param f  the message
 */
void at_blocks_list(const at_link *l, const at_frame *f) {
    const at_cluster *c    = at_master_cluster();
    at_block_info    *all  = at_xcalloc(c->nblocks + 1, sizeof *all);
    at_block_list     list = { all, (uint32_t)c->nblocks };
    at_buf            b    = { 0 };
    for (size_t i = 0; i < c->nblocks; i++) {
        all[i] = at_cluster_show_block(&c->blocks[i]);
    }

    if (at_encode_block_list(&b, &list) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_BLOCKS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(all);
}

/**
 * Reads one block that an admin signed, with their certificate, and finds out
 * who that is. Every master finds the same: it depends on the CA alone.
 * @param data   an encoded at_block_set of one block
 * @param len    its length
 * @param arena  owns what is decoded
 * @param set    set to the block
 * @param who    set to who signed it
 * @param info   set to what it does, and who did it; it points into who
 * @return       nonzero if it is valid
 */
static int read_block(const uint8_t *data, size_t len, at_arena *arena, at_block_set *set, at_signer *who, at_block_info *info) {
    const at_net *net = at_master_net();
    if (at_decode_block_set(arena, data, len, set) != AT_OK || set->nblocks != 1 || set->ncerts != 1) {
        return 0;
    }
    const at_block *b = &set->blocks[0];
    if (!at_block_check(at_net_tls(net), at_net_cluster(net), b, &set->certs[0], who)) {
        return 0;
    }
    *info = (at_block_info){ b->id, b->blocked, b->until, who->id, who->made, b->at };
    return 1;
}

/**
 * Tells watchers of the tasks that were taken over with the proof of a master
 * that is blocked now, and warns about them: an admin should look at them.
 * They stay: see docs/recovery.md.
 * @param id  the ID that was blocked or unblocked
 */
static void doubt_tasks(const char *id) {
    const at_cluster *c = at_master_cluster();
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        if (strcmp(t->by, id) != 0) {
            continue;
        }
        at_watch_task_changed(t, NULL);
        if (at_master_leading() && at_cluster_doubtful(c, t) && !at_task_final(t->state)) {
            at_log("warning: task %s/%s was taken over with the proof of master %s, which is blocked now: look at it", t->spec.owner, t->spec.task.id, id);
        }
    }
}

/**
 * Says what a block did, for whoever made it.
 * @param m        the block
 * @param n        how many were disconnected by it
 * @param message  set to what to tell
 * @param size     room in message
 */
static void describe_block(const at_block_info *m, size_t n, char *message, size_t size) {
    if (!m->blocked) {
        snprintf(message, size, "%s is not blocked any more", m->id);
        return;
    }
    if (strcmp(m->id, m->by) == 0) {
        snprintf(message, size, "%s is blocked, except for the certificate that you use now and newer ones; %zu disconnected", m->id, n);
        return;
    }
    snprintf(message, size, "%s is blocked: no certificate made for it until now works any more; %zu disconnected", m->id, n);
}

/**
 * Applies R_BLOCK: blocks certificates, or undoes that, and tells whoever
 * wanted it. From here on they are of no use, also to those who are connected.
 * @param r  the record
 */
void at_blocks_apply(const at_record *r) {
    at_arena      arena = { 0 };
    at_block_set  set;
    at_signer     who;
    at_block_info m;
    char          message[256];
    if (!read_block(r->data, r->len, &arena, &set, &who, &m)) {
        at_arena_free(&arena);
        return;
    }

    at_cluster_block(at_master_cluster(), &m, &set.blocks[0], &set.certs[0]);
    doubt_tasks(m.id);
    size_t n = at_peers_disconnect_blocked();
    if (r->num == blocking) {
        blocking = 0;
    }

    /* Workers keep the new set, in case all masters are lost. */
    if (at_master_leading()) {
        at_log("%s %s the certificates for %s", m.by, m.blocked ? "blocked" : "unblocked", m.id);
        at_blocks_send(NULL);
    }
    describe_block(&m, n, message, sizeof message);
    at_peers_tell_asker(r->num, AT_MSG_BLOCK, 1, message);
    at_arena_free(&arena);
}

/**
 * Replaces the blocks by the history that a recovery starts from, and keeps
 * that: task proofs are checked against it. Every master finds the same in it:
 * what is valid depends on the CA alone.
 * @param history  the history
 */
void at_blocks_start_history(const at_block_set *history) {
    const at_net *net = at_master_net();
    at_cluster   *c   = at_master_cluster();
    if (at_encode_block_set(&c->history, history) != AT_OK) {
        at_die("the journal holds a block history that is not valid");
    }

    at_cluster_clear_blocks(c);
    for (uint32_t i = 0; i < history->nblocks; i++) {
        const at_block *b    = &history->blocks[i];
        const at_cert  *cert = at_block_cert(history, b);
        at_signer       who;
        if (at_block_check(at_net_tls(net), at_net_cluster(net), b, cert, &who)) {
            at_block_info info = { b->id, b->blocked, b->until, who.id, who.made, b->at };
            at_cluster_block(c, &info, b, cert);
        }
    }
}
