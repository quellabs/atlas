/* Which master may lead a worker or manager: the instances of a cluster, and
 * the chain of recoveries between them. */
#include "check.h"
#include "core/util.h"
#include "net/instance.h"

#include <stdio.h>
#include <string.h>
#include <uv.h>

#define A 0xa1ull
#define B 0xb2ull
#define C 0xc3ull
#define D 0xd4ull
#define E 0xe5ull

static const char *const dirs[]  = { "inst-ca", "inst-ca2", "inst-worker" };
static const char *const files[] = { "ca.pem", "ca-key.pem", "cert.pem", "key.pem" };

static at_tls     *tls;
static at_recovery s1, s2, s3, s2b, s3b; /* B follows A, C B, D C; E also follows B; D again */
static uint8_t     signatures[5][AT_MAX_SIGNATURE];

static void remove_folder(const char *dir) {
    uv_fs_t req;
    char    path[64];
    for (size_t k = 0; k < sizeof files / sizeof *files; k++) {
        snprintf(path, sizeof path, "%s/%s", dir, files[k]);
        remove(path);
    }
    uv_fs_rmdir(NULL, &req, dir, NULL);
    uv_fs_req_cleanup(&req);
}

static void clean_up(void) {
    remove("inst.json");
    remove("inst.json.new");
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        remove_folder(dirs[i]);
    }
}

static at_recovery statement(uint64_t generation, uint64_t instance, uint64_t previous, const char *ca, uint8_t *signature) {
    at_recovery r = { "prod", generation, instance, previous, { 0 }, 1000 + instance, NULL, 0 };
    CHECK(at_recovery_sign(&r, ca, signature));
    return r;
}

static void setup(void) {
    char error[512];
    clean_up();
    CHECK(at_cert_create_ca("inst-ca", "test", error, sizeof error) && at_cert_create_ca("inst-ca2", "test", error, sizeof error));
    CHECK(at_cert_issue("inst-ca", "worker", "node-1", "inst-worker", 10, error, sizeof error));
    tls = at_tls_load("inst-worker", error, sizeof error);
    CHECK(tls != NULL);

    s1  = statement(1, B, A, "inst-ca", signatures[0]);
    s2  = statement(2, C, B, "inst-ca", signatures[1]);
    s3  = statement(3, D, C, "inst-ca", signatures[2]);
    s2b = statement(2, E, B, "inst-ca", signatures[3]);
    s3b = statement(3, D, C, "inst-ca", signatures[4]);
    s3b.made++; /* a statement of its own; its signature no longer fits */
    CHECK(at_recovery_sign(&s3b, "inst-ca", signatures[4]));
}

/* What a master of that instance says, with that chain. */
static int ask(const at_instance *have, uint64_t instance, at_recovery *chain, uint32_t n) {
    char       why[256] = "";
    at_welcome w        = { 1, 0, instance, n, chain, n, NULL, 0 };
    int        answer   = at_instance_check(tls, "prod", have, &w, why, sizeof why);
    CHECK((answer == AT_INSTANCE_REFUSED) == (*why != 0));
    return answer;
}

static void join(at_instance *have, uint64_t instance, at_recovery *chain, uint32_t n) {
    at_welcome w = { 1, 0, instance, n, chain, n, NULL, 0 };
    at_instance_take(have, &w);
}

static void test_new_cluster(void) {
    at_instance have = { 0 };
    CHECK(ask(&have, 0, NULL, 0) == AT_INSTANCE_SAME); /* nothing to keep, nothing to check */
    CHECK(ask(&have, A, NULL, 0) == AT_INSTANCE_NEW);
    join(&have, A, NULL, 0);
    CHECK(have.instance == A && have.generation == 0 && !have.from);
    CHECK(ask(&have, A, NULL, 0) == AT_INSTANCE_SAME);

    /* One made with --new-cluster again, or that keeps none. */
    CHECK(ask(&have, B, NULL, 0) == AT_INSTANCE_REFUSED);
    CHECK(ask(&have, 0, NULL, 0) == AT_INSTANCE_REFUSED);
    at_instance_free(&have);
}

static void test_recoveries(void) {
    at_instance have  = { 0 };
    at_recovery one[] = { s1 }, two[] = { s1, s2 }, three[] = { s1, s2, s3 }, fork[] = { s1, s2b };
    join(&have, A, NULL, 0);
    CHECK(ask(&have, B, one, 1) == AT_INSTANCE_NEW);
    join(&have, B, one, 1);
    CHECK(have.instance == B && have.generation == 1 && have.from == A && have.nchain == 1);
    CHECK(ask(&have, B, one, 1) == AT_INSTANCE_SAME);
    CHECK(ask(&have, A, NULL, 0) == AT_INSTANCE_REFUSED); /* the old masters */

    /* Two at once, after missing one. The first instance it came from stays. */
    CHECK(ask(&have, D, three, 3) == AT_INSTANCE_NEW);
    join(&have, D, three, 3);
    CHECK(have.instance == D && have.generation == 3 && have.from == A);
    CHECK(ask(&have, C, two, 2) == AT_INSTANCE_REFUSED); /* older */

    /* The same instance, with another history. */
    at_recovery other[] = { s1, s2, s3b };
    CHECK(ask(&have, D, other, 3) == AT_INSTANCE_REFUSED);

    /* A fork: two that follow B. A worker at B may take either; one at C
     * cannot take E. */
    at_instance at_b = { 0 }, at_c = { 0 };
    join(&at_b, B, one, 1);
    join(&at_c, C, two, 2);
    CHECK(ask(&at_b, E, fork, 2) == AT_INSTANCE_NEW && ask(&at_b, C, two, 2) == AT_INSTANCE_NEW);
    CHECK(ask(&at_c, E, fork, 2) == AT_INSTANCE_REFUSED);
    at_instance_free(&at_b);
    at_instance_free(&at_c);
    at_instance_free(&have);
}

static void test_bad_chains(void) {
    at_instance have = { 0 };
    uint8_t     signature[AT_MAX_SIGNATURE];
    join(&have, A, NULL, 0);

    /* Signed by another CA, changed after signing, of another cluster. */
    at_recovery stranger[] = { statement(1, B, A, "inst-ca2", signature) };
    CHECK(ask(&have, B, stranger, 1) == AT_INSTANCE_REFUSED);
    at_recovery changed[] = { s1 };
    changed[0].previous   = C;
    CHECK(ask(&have, B, changed, 1) == AT_INSTANCE_REFUSED);
    at_recovery renamed[] = { s1 };
    renamed[0].cluster    = "test";
    CHECK(ask(&have, B, renamed, 1) == AT_INSTANCE_REFUSED);

    /* Not following each other, not ending in the master's, incomplete. */
    at_recovery gap[] = { s1, s3 }, three[] = { s1, s2, s3 };
    CHECK(ask(&have, D, gap, 2) == AT_INSTANCE_REFUSED);
    CHECK(ask(&have, E, three, 3) == AT_INSTANCE_REFUSED);
    at_welcome short_chain = { 1, 0, D, 3, three, 2, NULL, 0 };
    char       why[256];
    CHECK(at_instance_check(tls, "prod", &have, &short_chain, why, sizeof why) == AT_INSTANCE_REFUSED);

    /* Without certificates no recovery can be checked. */
    at_welcome one = { 1, 0, B, 1, three, 1, NULL, 0 };
    CHECK(at_instance_check(NULL, "prod", &have, &one, why, sizeof why) == AT_INSTANCE_REFUSED);
    at_instance_free(&have);
}

static void test_file(void) {
    at_instance have = { 0 }, read = { 0 };
    at_recovery two[] = { s1, s2 };
    char        why[256];
    CHECK(at_instance_load(&read, "inst.json", why, sizeof why) && !read.instance); /* none yet */

    join(&have, A, NULL, 0);
    join(&have, C, two, 2);
    CHECK(at_instance_save(&have, "inst.json"));
    CHECK(at_instance_load(&read, "inst.json", why, sizeof why));
    CHECK(read.instance == C && read.generation == 2 && read.from == A && read.nchain == 2);
    CHECK(ask(&read, C, two, 2) == AT_INSTANCE_SAME);
    at_instance_free(&read);

    /* The masters: a new list replaces the old one, and is kept. */
    at_master old[] = {
        { "m1", "10.0.0.1:7400", "", 1, 0 },
        { "m2", "10.0.0.2:7400", "", 1, 0 }
    },
              now[] = { { "m3", "10.0.0.3:7400", "", 1, 0 } };
    CHECK(at_instance_set_masters(&have, old, 2));
    CHECK(!at_instance_set_masters(&have, old, 2)); /* the same again */
    CHECK(at_instance_set_masters(&have, now, 1) && have.nmasters == 1);
    CHECK(at_instance_save(&have, "inst.json") && at_instance_load(&read, "inst.json", why, sizeof why));
    CHECK(read.nmasters == 1 && !strcmp(read.masters[0], "10.0.0.3:7400") && read.instance == C && !read.master[0]);
    at_instance_free(&read);

    /* A master keeps one master to ask, not a list. */
    at_instance_set_masters(&have, NULL, 0);
    snprintf(have.master, sizeof have.master, "%s", "10.0.0.2:7400");
    CHECK(at_instance_save(&have, "inst.json") && at_instance_load(&read, "inst.json", why, sizeof why));
    CHECK(!strcmp(read.master, "10.0.0.2:7400") && !read.nmasters && read.instance == C);
    at_instance_free(&read);

    /* Leaving forgets the masters too, with the rest. */
    CHECK(at_instance_leave("inst.json", why, sizeof why) && at_instance_load(&read, "inst.json", why, sizeof why));
    CHECK(!read.instance && !read.nmasters && !read.nchain && !read.master[0]);
    at_instance_free(&read);

    /* What Atlas did not write is refused. */
    static const char *const bad[] = { "[]", "{\"instance\": 5}", "{\"instance\": \"00000000000000c3\", \"generation\": 2}",
                                       "{\"generation\": 1, \"chain\": []}", "{\"instance\": \"00000000000000c3\", \"generation\": 1, \"chain\": [\"00\"]}",
                                       "{\"masters\": \"10.0.0.1:7400\"}", "{\"masters\": [1]}",
                                       "{\"master\": [\"10.0.0.1:7400\"]}", "{\"master\": \"\"}" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(at_replace_file("inst.json", bad[i], strlen(bad[i]), 0600));
        CHECK(!at_instance_load(&read, "inst.json", why, sizeof why) && strstr(why, "inst.json") && !read.instance);
    }
    at_instance_free(&have);
}

/* Leaving keeps the blocks, and so does joining another instance after it:
 * they stay until a master sends its own. */
static void test_leave_keeps_blocks(void) {
    static const uint8_t sig[] = { 1, 2, 3 }, der[] = { 4, 5, 6 };
    at_block             blk  = { "prod", "w9", 1, 100, 90, { 0 }, sig, sizeof sig };
    at_cert              cert = { der, sizeof der };
    at_block_set         set  = { &blk, 1, &cert, 1 };
    at_buf               kept = { 0 };
    at_instance          have = { 0 }, read = { 0 };
    at_recovery          two[] = { s1, s2 };
    char                 why[256];

    join(&have, C, two, 2);
    CHECK(at_encode_block_set(&kept, &set) == AT_OK && at_instance_set_blocks(&have, kept.data, kept.len));
    CHECK(at_instance_save(&have, "inst.json"));
    CHECK(at_instance_leave("inst.json", why, sizeof why) && at_instance_load(&read, "inst.json", why, sizeof why));
    CHECK(!read.instance && !read.nchain && !read.from);
    CHECK(read.blocks.len == kept.len && memcmp(read.blocks.data, kept.data, kept.len) == 0);

    /* It may join any instance now; the blocks go with it. */
    CHECK(ask(&read, D, NULL, 0) == AT_INSTANCE_NEW);
    join(&read, D, NULL, 0);
    CHECK(at_instance_save(&read, "inst.json"));
    at_instance_free(&read);
    CHECK(at_instance_load(&read, "inst.json", why, sizeof why) && read.instance == D);
    CHECK(read.blocks.len == kept.len && memcmp(read.blocks.data, kept.data, kept.len) == 0);

    at_instance_free(&read);
    at_instance_free(&have);
    at_buf_free(&kept);
}

int main(void) {
    setup();
    test_new_cluster();
    test_recoveries();
    test_bad_chains();
    test_file();
    test_leave_keeps_blocks();
    at_tls_free(tls);
    clean_up();
    puts("test_instance ok");
    return 0;
}
