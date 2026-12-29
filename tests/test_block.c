/* Blocks that admins sign, the block history that a recovery starts from, and the proofs of
 * tasks that masters sign. */
#include "certs.h"
#include "check.h"
#include "core/util.h"
#include "net/block.h"
#include "net/proof.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define HOUR 3600

static const char *const dirs[] = { "blk-ca", "blk-alice", "blk-bob", "blk-node", "blk-master" };

static at_tls  *tls;
static at_buf   alice, bob, node; /* certificates */
static uint64_t now;

static void clean_up(void) {
    remove_cert_folders(dirs, sizeof dirs / sizeof *dirs);
}

static void setup(void) {
    char error[512];
    clean_up();
    CHECK(at_cert_create_ca("blk-ca", "prod", error, sizeof error));
    CHECK(at_cert_issue("blk-ca", "admin", "alice", "blk-alice", 10, error, sizeof error));
    CHECK(at_cert_issue("blk-ca", "admin", "bob", "blk-bob", 10, error, sizeof error));
    CHECK(at_cert_issue("blk-ca", "worker", "node-1", "blk-node", 10, error, sizeof error));
    CHECK(at_cert_issue("blk-ca", "master", "m1", "blk-master", 10, error, sizeof error));
    tls = at_tls_load("blk-alice", error, sizeof error);
    CHECK(tls && at_cert_read("blk-alice", &alice) && at_cert_read("blk-bob", &bob) && at_cert_read("blk-node", &node));
    now = (uint64_t)time(NULL);
}

/* A block that someone signed, with room for its signature. */
typedef struct {
    at_block b;
    at_cert  cert;
    uint8_t  signature[AT_MAX_SIGNATURE];
} signed_block;

static void sign(signed_block *s, const char *dir, const at_buf *cert, const char *id, int blocked, uint64_t at, uint64_t until) {
    s->b    = (at_block){ "prod", id, (uint8_t)blocked, blocked ? until : 0, at, { 0 }, NULL, 0 };
    s->cert = (at_cert){ cert->data, (uint32_t)cert->len };
    CHECK(at_block_sign(&s->b, &s->cert, dir, s->signature));
}

static void test_signing(void) {
    signed_block s;
    at_signer    who;
    sign(&s, "blk-alice", &alice, "node-1", 1, now, now);
    CHECK(at_block_check(tls, "prod", &s.b, &s.cert, &who) && !strcmp(who.id, "alice") && !strcmp(who.role, "admin"));
    CHECK(who.made <= now + AT_CERT_EARLY && who.expires > now + 9 * 86400);

    /* A new block needs a certificate that is valid now, by the same rule as
     * a proof: not before it starts, nor after it expires. */
    uint64_t starts = who.made - AT_CERT_EARLY;
    CHECK(at_tls_signer_valid(&who, now) && !at_tls_signer_valid(&who, starts - 1) && !at_tls_signer_valid(&who, who.expires + 1));

    /* Not with another certificate, cluster or content. */
    at_cert other = { bob.data, (uint32_t)bob.len };
    CHECK(!at_block_check(tls, "prod", &s.b, &other, &who) && !at_block_check(tls, "other", &s.b, &s.cert, &who) && !at_block_check(tls, "prod", &s.b, NULL, &who));
    s.b.until++;
    CHECK(!at_block_check(tls, "prod", &s.b, &s.cert, &who));

    /* Only an admin may block. */
    sign(&s, "blk-node", &node, "node-2", 1, now, now);
    CHECK(!at_block_check(tls, "prod", &s.b, &s.cert, &who));
}

/* Puts the history together from sets of one block each, in the order given. */
static int history(signed_block *const *blocks, size_t n, uint64_t when, at_block_set *out, at_buf *encoded) {
    at_block_set sets[8];
    uint32_t     records = 0;
    for (size_t i = 0; i < n; i++) {
        sets[i] = (at_block_set){ &blocks[i]->b, 1, &blocks[i]->cert, 1 };
    }
    CHECK(at_block_history(tls, "prod", sets, n, when, out, &records));
    encoded->len = 0;
    CHECK(at_encode_block_set(encoded, out) == AT_OK);
    return (int)records;
}

static void test_order(void) {
    signed_block block, unblock, other;
    at_block_set h1, h2;
    at_buf       e1 = { 0 }, e2 = { 0 };
    sign(&block, "blk-alice", &alice, "node-1", 1, now - 20, now - 20);
    sign(&unblock, "blk-bob", &bob, "node-1", 0, now - 10, 0);
    sign(&other, "blk-alice", &alice, "node-2", 1, now - 15, now - 15);

    /* The last one for each ID counts, whoever brought which, and each once. */
    signed_block *one[] = { &block, &unblock, &other, &block }, *two[] = { &other, &block, &unblock };
    CHECK(history(one, 4, now, &h1, &e1) == 3 && history(two, 3, now, &h2, &e2) == 3);
    CHECK(e1.len == e2.len && !memcmp(e1.data, e2.data, e1.len));
    CHECK(h1.nblocks == 2 && !strcmp(h1.blocks[0].id, "node-2") && !strcmp(h1.blocks[1].id, "node-1") && !h1.blocks[1].blocked && h1.ncerts == 2);
    at_block_set_free(&h1);
    at_block_set_free(&h2);
    at_buf_free(&e1);
    at_buf_free(&e2);
}

static void test_blocked_admin(void) {
    signed_block block_bob, late, early;
    at_block_set h;
    at_buf       e = { 0 };
    sign(&early, "blk-bob", &bob, "node-3", 1, now - 30, now - 30);
    sign(&block_bob, "blk-alice", &alice, "bob", 1, now - 20, now + 100);
    sign(&late, "blk-bob", &bob, "node-1", 1, now - 10, now - 10);

    /* What bob did before alice blocked him counts; what he did after does not. */
    signed_block *all[] = { &late, &block_bob, &early };
    history(all, 3, now, &h, &e);
    CHECK(h.nblocks == 2 && !strcmp(h.blocks[0].id, "node-3") && !strcmp(h.blocks[1].id, "bob"));
    at_block_set_free(&h);
    at_buf_free(&e);
}

static void test_time(void) {
    signed_block block, unblock, future, wide;
    at_block_set h;
    at_buf       e       = { 0 };
    uint64_t     expired = now + 20 * 86400;
    sign(&block, "blk-alice", &alice, "node-1", 1, now, now);
    sign(&unblock, "blk-bob", &bob, "node-2", 0, now, 0);

    /* Once the certificates have expired, a block still counts; an unblock not. */
    signed_block *both[] = { &block, &unblock };
    CHECK(history(both, 2, expired, &h, &e) == 1 && h.nblocks == 1 && h.blocks[0].blocked);
    at_block_set_free(&h);

    /* Nothing from the future, and nothing that blocks what is made long after. */
    sign(&future, "blk-alice", &alice, "node-3", 1, now + 2 * HOUR, now + 2 * HOUR);
    sign(&wide, "blk-alice", &alice, "node-4", 1, now, now + 2 * HOUR);
    signed_block *odd[] = { &future, &wide };
    CHECK(history(odd, 2, now, &h, &e) == 0 && h.nblocks == 0);
    at_block_set_free(&h);
    at_buf_free(&e);
}

/* Encodes blocks as a master sends them to a worker. */
static void encode(at_buf *out, signed_block *const *blocks, uint32_t n) {
    at_block     b[4];
    at_cert      c[4];
    at_block_set s = { b, n, c, n };
    for (uint32_t i = 0; i < n; i++) {
        s.blocks[i] = blocks[i]->b;
        s.certs[i]  = blocks[i]->cert;
    }
    out->len = 0;
    CHECK(at_encode_block_set(out, &s) == AT_OK);
}

/* A worker refuses a master by the blocks it keeps, if an admin signed them. */
static void test_refusing(void) {
    signed_block block, forged, other;
    at_buf       kept = { 0 };
    CHECK(!at_block_refuses(tls, "prod", &kept, "m1", now, now));
    sign(&block, "blk-alice", &alice, "m1", 1, now, now);
    sign(&other, "blk-bob", &bob, "node-1", 1, now, now);

    /* Not one that was made after it, nor another master. */
    encode(&kept, (signed_block *[]){ &other, &block }, 2);
    CHECK(at_block_refuses(tls, "prod", &kept, "m1", now, now) && !at_block_refuses(tls, "prod", &kept, "m1", now + 1, now));
    CHECK(!at_block_refuses(tls, "prod", &kept, "m2", now, now) && !at_block_refuses(tls, "other", &kept, "m1", now, now));

    /* A thief cannot make a worker refuse the real masters. */
    sign(&forged, "blk-node", &node, "m2", 1, now, now);
    encode(&kept, (signed_block *[]){ &forged }, 1);
    CHECK(!at_block_refuses(tls, "prod", &kept, "m2", now, now));
    block.b.id = "m3";
    encode(&kept, (signed_block *[]){ &block }, 1);
    CHECK(!at_block_refuses(tls, "prod", &kept, "m3", now, now));
    at_buf_free(&kept);
}

/* Tells whether what a refused m1 brings undoes its block. What is kept then
 * has that, and still the block of node-1. */
static int lifts(const at_buf *kept, signed_block *brought) {
    at_buf sent = { 0 }, keep = { 0 };
    encode(&sent, &brought, 1);
    int ok = at_block_lift(tls, "prod", kept, &sent, "m1", now - 50, now, &keep);
    CHECK(!ok || (!at_block_refuses(tls, "prod", &keep, "m1", now - 50, now) && at_block_refuses(tls, "prod", &keep, "node-1", now - 50, now)));
    at_buf_free(&sent);
    at_buf_free(&keep);
    return ok;
}

static void test_lifting(void) {
    signed_block block, node_1, undone, old, forged, again, no_bob;
    at_buf       kept = { 0 };
    sign(&block, "blk-alice", &alice, "m1", 1, now - 20, now - 20);
    sign(&node_1, "blk-alice", &alice, "node-1", 1, now - 20, now - 20);
    encode(&kept, (signed_block *[]){ &block, &node_1 }, 2);

    /* A later one that an admin signed, also within the same second. */
    sign(&undone, "blk-bob", &bob, "m1", 0, now - 10, 0);
    CHECK(lifts(&kept, &undone));
    sign(&undone, "blk-alice", &alice, "m1", 0, now - 20, 0);
    CHECK(lifts(&kept, &undone));

    /* Not one from before the block, one that a thief made, one for another ID, or another block. */
    sign(&old, "blk-bob", &bob, "m1", 0, now - 30, 0);
    sign(&forged, "blk-node", &node, "m1", 0, now - 10, 0);
    sign(&again, "blk-bob", &bob, "m1", 1, now - 10, now - 10);
    CHECK(!lifts(&kept, &old) && !lifts(&kept, &forged) && !lifts(&kept, &again) && !lifts(&kept, &node_1));

    /* Nor from an admin who is blocked. */
    sign(&no_bob, "blk-alice", &alice, "bob", 1, now, now + 100);
    encode(&kept, (signed_block *[]){ &block, &node_1, &no_bob }, 3);
    sign(&undone, "blk-bob", &bob, "m1", 0, now - 10, 0);
    CHECK(!lifts(&kept, &undone));
    at_buf_free(&kept);
}

static void test_proofs(void) {
    static uint8_t signature[AT_MAX_SIGNATURE];
    const char    *args[] = { "--secret" };
    at_buf         master = { 0 };
    at_signer      who;
    at_task        task = {
        .id = "web.1", .image = "nginx", .resources = { 100, 1 << 26 },
                .args = args, .nargs = 1
    };
    at_task_proof p = {
        { "services", task },
        42,
        { NULL,       0    },
        NULL,
        0
    };
    CHECK(at_cert_read("blk-master", &master));
    at_cert cert = { master.data, (uint32_t)master.len };
    CHECK(at_proof_sign(&p, "prod", "node-1", &cert, "blk-master", signature));
    CHECK(at_proof_check(tls, "prod", "node-1", &p, &who) && !strcmp(who.id, "m1") && !strcmp(who.role, "master"));

    /* Its certificate must be valid now: not before it starts, nor after it
     * expires. It starts AT_CERT_EARLY before it was made. */
    uint64_t starts = who.made - AT_CERT_EARLY;
    CHECK(at_tls_signer_valid(&who, (uint64_t)time(NULL)));
    CHECK(at_tls_signer_valid(&who, starts) && !at_tls_signer_valid(&who, starts - 1));
    CHECK(at_tls_signer_valid(&who, who.expires) && !at_tls_signer_valid(&who, who.expires + 1));

    /* What a label leaves out is not signed: the worker keeps the rest. */
    at_task_strip(&p.start);
    CHECK(at_proof_check(tls, "prod", "node-1", &p, &who));

    /* Not for another node, cluster, instance or task. */
    CHECK(!at_proof_check(tls, "prod", "node-2", &p, &who) && !at_proof_check(tls, "other", "node-1", &p, &who));
    p.instance = 43;
    CHECK(!at_proof_check(tls, "prod", "node-1", &p, &who));
    p.instance         = 42;
    p.start.task.image = "evil";
    CHECK(!at_proof_check(tls, "prod", "node-1", &p, &who));
    p.start.task.image = "nginx";

    /* Only a master's key makes a proof. */
    at_cert admin = { alice.data, (uint32_t)alice.len };
    CHECK(at_proof_sign(&p, "prod", "node-1", &admin, "blk-alice", signature) && !at_proof_check(tls, "prod", "node-1", &p, &who));
    p.master = (at_cert){ NULL, 0 };
    CHECK(!at_proof_check(tls, "prod", "node-1", &p, &who));
    at_buf_free(&master);
}

int main(void) {
    setup();
    test_proofs();
    test_signing();
    test_order();
    test_blocked_admin();
    test_time();
    test_refusing();
    test_lifting();
    at_tls_free(tls);
    at_buf_free(&alice);
    at_buf_free(&bob);
    at_buf_free(&node);
    clean_up();
    puts("test_block ok");
    return 0;
}
