/* Who may connect to whom. The bytes themselves are covered by test_transport. */
#include "atlas/session.h"
#include "atlas/tls.h"
#include "certs.h"
#include "check.h"
#include "core/util.h"
#include "net/block.h"
#include "net/instance.h"
#include "net/program.h"
#include "net/tls.h"

#include <mbedtls/x509_crt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#define ADDR "127.0.0.1:17420"

static at_net *server_net, *client_net;

static struct {
    int hellos, accepted, messages; /* at the server */
    int ready, fatal, received;     /* at the client */
} seen;

/* ---- certificates ---- */

static const char *const dirs[] = { "tls-ca", "tls-ca2", "tls-master", "tls-worker", "tls-worker2", "tls-manager", "tls-admin", "tls-stranger", "tls-old", "tls-lookup" };

static void clean_up(void) {
    remove_cert_folders(dirs, sizeof dirs / sizeof *dirs);
}

static int issue(const char *ca, const char *role, const char *id, const char *dir, int days) {
    char error[512] = "";
    int  ok         = at_cert_issue(ca, role, id, dir, days, error, sizeof error);
    CHECK(ok == !*error);
    return ok;
}

static at_tls *load(const char *dir) {
    char    error[512] = "";
    at_tls *t          = at_tls_load(dir, error, sizeof error);
    if (!t) {
        CHECK(*error);
    }
    return t;
}

/* Checks a certificate as an HTTPS client does: against the CA, and a name. */
static int checks_out(const char *dir, const char *name) {
    mbedtls_x509_crt ca, cert;
    char             path[64];
    uint32_t         flags = 0;
    mbedtls_x509_crt_init(&ca);
    mbedtls_x509_crt_init(&cert);
    snprintf(path, sizeof path, "%s/ca.pem", dir);
    int ok = mbedtls_x509_crt_parse_file(&ca, path) == 0;

    snprintf(path, sizeof path, "%s/cert.pem", dir);
    ok = ok && mbedtls_x509_crt_parse_file(&cert, path) == 0;
    ok = ok && mbedtls_x509_crt_verify(&cert, &ca, NULL, name, &flags, NULL, NULL) == 0;
    mbedtls_x509_crt_free(&ca);
    mbedtls_x509_crt_free(&cert);
    return ok;
}

/* Managers that use the API check a master's certificate by its name, which
 * is the same in every cluster; only masters have it. */
static void test_master_name(void) {
    CHECK(checks_out("tls-master", AT_MASTER_NAME));
    CHECK(!checks_out("tls-master", "127.0.0.1"));
    CHECK(!checks_out("tls-master", "m1"));
    CHECK(!checks_out("tls-worker", AT_MASTER_NAME));
    CHECK(!checks_out("tls-manager", AT_MASTER_NAME));
}

static void test_certificates(void) {
    char error[512];
    CHECK(at_cert_create_ca("tls-ca", "test", error, sizeof error) && at_cert_create_ca("tls-ca2", "other", error, sizeof error));
    CHECK(!at_cert_create_ca("tls-ca", "test", error, sizeof error)); /* never replaced */
    CHECK(!at_cert_create_ca("tls-x", "Not a name", error, sizeof error));

    CHECK(issue("tls-ca", "master", "m1", "tls-master", 10));
    CHECK(issue("tls-ca", "worker", "node-1", "tls-worker", 10));
    CHECK(issue("tls-ca", "worker", "node-2", "tls-worker2", 10));
    CHECK(issue("tls-ca", "manager", "services", "tls-manager", 10));
    CHECK(issue("tls-ca", "admin", "floris", "tls-admin", 10));
    CHECK(issue("tls-ca", "lookup", "lookup", "tls-lookup", 10)); /* for lookups from containers */
    CHECK(issue("tls-ca2", "worker", "node-1", "tls-stranger", 10));
    CHECK(issue("tls-ca", "worker", "node-1", "tls-old", -1));

    CHECK(!issue("tls-ca", "worker", "node-1", "tls-worker", 10)); /* never replaced */
    CHECK(!issue("tls-ca", "king", "node-1", "tls-x", 10));
    CHECK(!issue("tls-ca", "worker", "node,OU=admin", "tls-x", 10));
    CHECK(!issue("tls-ca", "worker", "", "tls-x", 10));
    CHECK(!issue("tls-worker", "worker", "node-1", "tls-x", 10)); /* not a CA */

    at_tls *good = load("tls-worker");
    CHECK(good && strcmp(at_tls_cluster(good), "test") == 0);
    at_tls_free(good);

    /* Every identity is of the cluster that its CA names. */
    char cluster[64];
    CHECK(at_cert_ca_cluster("tls-ca2", cluster, sizeof cluster) && strcmp(cluster, "other") == 0);
    CHECK(at_cert_ca_cluster("tls-stranger", cluster, sizeof cluster) && strcmp(cluster, "other") == 0);
    CHECK(!at_cert_ca_cluster("tls-nowhere", cluster, sizeof cluster));

    CHECK(!load("tls-old")); /* expired */
    CHECK(!load("tls-nowhere"));
    CHECK(rename("tls-worker/key.pem", "tls-worker/x") == 0 && rename("tls-worker2/key.pem", "tls-worker/key.pem") == 0);
    CHECK(!load("tls-worker")); /* another one's key */
    CHECK(rename("tls-worker/key.pem", "tls-worker2/key.pem") == 0 && rename("tls-worker/x", "tls-worker/key.pem") == 0);
}

/* ---- connecting ---- */

static void on_hello(at_peer *p, uint64_t epoch, void *ctx) {
    (void)epoch;
    (void)ctx;

    /* The certificates have just been made. */
    const at_conn *conn = at_peer_conn(p);
    uint64_t       made = at_conn_peer_made(conn), now = (uint64_t)time(NULL);
    CHECK(at_conn_peer_id(conn) ? made <= now && made + 600 > now : made == 0);
    seen.hellos++;
    seen.accepted += at_peer_accept(p, 1) == AT_OK;
}

static void on_peer_message(at_peer *p, const at_frame *f, void *ctx) {
    (void)ctx;
    at_buf b = { (uint8_t *)(uintptr_t)f->data, f->len, f->len };
    seen.messages++;
    CHECK(at_peer_send(p, f->type, f->request_id, &b) == AT_OK);
}

static void on_peer_close(at_peer *p, int reason, void *ctx) {
    (void)p;
    (void)reason;
    (void)ctx;
}

static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    static uint8_t data[100000];
    at_buf         b = { data, sizeof data, sizeof data };
    seen.ready++;
    for (int i = 0; i < 20; i++) {
        CHECK(at_client_send(c, AT_MSG_CLAIM, 0, &b) == AT_OK);
    }
}

static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    CHECK(f->len == 100000);
    seen.received++;
}

static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)reason;
    (void)ctx;
}

static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)message;
    (void)ctx;
    seen.fatal = code;
}

static at_net *make_net(const char *dir) {
    at_net_options o = at_net_defaults();
    o.tls            = dir ? load(dir) : NULL;
    CHECK(!dir || o.tls);
    at_net *net = at_net_create(&o);
    CHECK(net);
    return net;
}

static at_server *pair_server; /* of the test that runs */
static at_client *pair_client;

/* Starts a server and a client, with the certificates in a directory each, or
 * NULL. They have networks of their own, which take turns. */
static void open_pair(const char *server_dir, const char *client_dir, uint8_t role, const char *id, const at_client_handlers *ch) {
    static const at_server_handlers sh        = { on_hello, on_peer_message, on_peer_close };
    static const char *const        masters[] = { ADDR };
    memset(&seen, 0, sizeof seen);
    server_net          = make_net(server_dir);
    client_net          = make_net(client_dir);
    pair_server         = at_server_start(server_net, ADDR, &sh, NULL);
    at_client_options o = { .masters = masters, .nmasters = 1, .id = id, .role = role };
    pair_client         = at_client_start(client_net, &o, ch, NULL);
    CHECK(pair_server && pair_client);
}

static void turn(void) {
    uv_run(at_net_loop(server_net), UV_RUN_NOWAIT);
    uv_run(at_net_loop(client_net), UV_RUN_NOWAIT);
    uv_sleep(1);
}

static void close_pair(void) {
    at_client_stop(pair_client);
    at_net_destroy(client_net);
    at_net_destroy(server_net);
    at_client_free(pair_client);
    at_server_free(pair_server);
}

/* Lets a client connect to a server. */
static void try_connect(const char *server_dir, const char *client_dir, uint8_t role, const char *id) {
    static const at_client_handlers ch = { on_ready, on_message, on_down, on_fatal, NULL };
    open_pair(server_dir, client_dir, role, id, &ch);
    for (int i = 0; i < 400 && seen.received < 20 && !seen.fatal; i++) {
        turn();
    }
    close_pair();
}

static int connects(const char *server_dir, const char *client_dir, uint8_t role, const char *id) {
    try_connect(server_dir, client_dir, role, id);
    if (seen.received == 20) {
        CHECK(seen.accepted == 1 && seen.ready == 1 && seen.messages == 20);
        return 1;
    }
    CHECK(seen.accepted == 0 && seen.ready == 0 && seen.messages == 0);
    return 0;
}

static void test_roles(void) {
    CHECK(connects("tls-master", "tls-worker", AT_ROLE_WORKER, "node-1"));
    CHECK(connects("tls-master", "tls-manager", AT_ROLE_MANAGER, "services"));
    CHECK(connects("tls-master", "tls-admin", AT_ROLE_ADMIN, "cli-1234"));

    /* A certificate is good for one role and ID only. */
    CHECK(!connects("tls-master", "tls-worker", AT_ROLE_WORKER, "node-2") && seen.fatal == AT_REJECT_DENIED);
    CHECK(!connects("tls-master", "tls-worker", AT_ROLE_MANAGER, "node-1") && seen.fatal == AT_REJECT_DENIED);
    CHECK(!connects("tls-master", "tls-worker", AT_ROLE_ADMIN, "node-1") && seen.fatal == AT_REJECT_DENIED);
    CHECK(!connects("tls-master", "tls-manager", AT_ROLE_ADMIN, "services") && seen.fatal == AT_REJECT_DENIED);
    CHECK(!connects("tls-master", "tls-master", AT_ROLE_ADMIN, "m1") && seen.fatal == AT_REJECT_DENIED);

    /* Only a master can be connected to. Here the impostor's own mbedTLS already
     * refuses; that the client does too takes other software to see (openssl
     * s_server, with a worker's certificate). */
    CHECK(!connects("tls-worker", "tls-worker2", AT_ROLE_WORKER, "node-2") && seen.hellos == 0);
    CHECK(!connects("tls-admin", "tls-worker", AT_ROLE_WORKER, "node-1") && seen.hellos == 0);

    /* Another CA, whichever side it is on. */
    CHECK(!connects("tls-master", "tls-stranger", AT_ROLE_WORKER, "node-1") && seen.hellos == 0 && !seen.fatal);

    /* TLS on one side only. */
    CHECK(!connects("tls-master", NULL, AT_ROLE_WORKER, "node-1") && seen.hellos == 0);
    CHECK(!connects(NULL, "tls-worker", AT_ROLE_WORKER, "node-1") && seen.hellos == 0);
    CHECK(connects(NULL, NULL, AT_ROLE_WORKER, "node-1"));
}

/* Hands what one session has to send to the other, and lets it go on.
 * Returns what at_tls_handshake returned for the receiver. */
static int pass(at_tls_session *from, at_tls_session *to) {
    size_t   n;
    uint8_t *data = at_tls_take(from, &n);
    at_tls_feed(to, data, n);
    int r = at_tls_handshake(to);
    free(data);
    return r;
}

/* A client that does not trust the master's CA refuses it unencrypted, which
 * mbedTLS at the master reports as a record whose MAC is wrong. The master's
 * error says which alert it was instead. */
static void test_refused(void) {
    at_tls         *master = load("tls-master"), *stranger = load("tls-stranger");
    at_tls_session *server = at_tls_open(master, 1), *client = at_tls_open(stranger, 0);
    CHECK(master && stranger && server && client);
    CHECK(at_tls_handshake(client) == 0);

    int s = 0, c = 0;
    for (int i = 0; i < 10 && s == 0; i++) {
        s = pass(client, server);
        c = c == 0 ? pass(server, client) : c;
    }
    CHECK(c == AT_TLS_FAIL && s == AT_TLS_FAIL);
    CHECK(strstr(at_tls_error(server), "TLS alert unknown_ca") != NULL);
    at_tls_close(server);
    at_tls_close(client);
    at_tls_free(master);
    at_tls_free(stranger);
}

/* ---- certificates that a master passes on ---- */

/* Checks the certificate in a folder as a leader checks one that a follower
 * passes on for an admin (docs/web.md). */
static int passed_on(at_tls *t, const char *dir, int corrupt, at_signer *who) {
    mbedtls_x509_crt cert;
    char             path[64];
    mbedtls_x509_crt_init(&cert);
    snprintf(path, sizeof path, "%s/cert.pem", dir);
    CHECK(mbedtls_x509_crt_parse_file(&cert, path) == 0);

    uint8_t der[4096];
    CHECK(cert.raw.len <= sizeof der);
    memcpy(der, cert.raw.p, cert.raw.len);
    der[cert.raw.len - 1] ^= (uint8_t)corrupt; /* in the signature */
    int ok = at_tls_check_cert(t, der, cert.raw.len, who);
    mbedtls_x509_crt_free(&cert);
    return ok;
}

static void test_passed_on(void) {
    at_tls   *master = load("tls-master");
    at_signer who;
    uint64_t  now = (uint64_t)time(NULL);
    CHECK(passed_on(master, "tls-admin", 0, &who));
    CHECK(strcmp(who.role, "admin") == 0 && strcmp(who.id, "floris") == 0 && at_tls_signer_valid(&who, now));
    CHECK(passed_on(master, "tls-manager", 0, &who) && strcmp(who.role, "manager") == 0); /* the role is for the caller */

    /* Not of our CA, changed, or no certificate at all. */
    CHECK(!passed_on(master, "tls-stranger", 0, &who));
    CHECK(!passed_on(master, "tls-admin", 1, &who));
    CHECK(!at_tls_check_cert(master, (const uint8_t *)"admin", 5, &who));

    /* One that has expired is ours, but not valid now. */
    CHECK(passed_on(master, "tls-old", 0, &who) && !at_tls_signer_valid(&who, now));
    at_tls_free(master);
}

/* ---- signed programs ---- */

static void test_signatures(void) {
    uint8_t         signature[AT_MAX_SIGNATURE];
    at_program_file p;
    at_net         *ours = make_net("tls-worker"), *none = make_net(NULL), *other = make_net("tls-stranger");
    at_program_describe(&p);
    p.info.made = 1234;
    CHECK(!at_program_signed(&p.info, ours));
    CHECK(!at_program_sign(&p.info, "tls-worker", signature)); /* not a CA */

    CHECK(at_program_sign(&p.info, "tls-ca", signature));
    CHECK(at_program_signed(&p.info, ours) && !at_program_signed(&p.info, none) && !at_program_signed(&p.info, other));
    p.info.made++;
    CHECK(!at_program_signed(&p.info, ours));
    p.info.made--;
    p.info.hash[31] ^= 1;
    CHECK(!at_program_signed(&p.info, ours));

    /* This test is an Atlas program itself, in a way. */
    char   path[1024];
    size_t size = sizeof path;
    CHECK(uv_exepath(path, &size) == 0 && at_program_read(&p, path));
    CHECK(p.info.protocol == AT_PROTOCOL_VERSION && p.info.oldest == AT_PROTOCOL_OLDEST && p.info.state == AT_STATE_VERSION && p.info.state_oldest == AT_STATE_OLDEST && p.info.size > 10000);
    CHECK(!at_program_read(&p, "tls-ca/ca.pem") && !at_program_read(&p, "tls-nowhere"));
    at_net_destroy(ours);
    at_net_destroy(none);
    at_net_destroy(other);
}

/* ---- where the master that a worker is connected to is reached ---- */

static char named[64]; /* what on_master said last */
static int  nnamed, ready_when_named;

static void on_named(at_client *c, const char *api, void *ctx) {
    (void)c;
    (void)ctx;
    snprintf(named, sizeof named, "%s", api);
    nnamed++;
    ready_when_named = seen.ready;
}

static void on_ready_quiet(at_client *c, void *ctx) {
    (void)c;
    (void)ctx;
    seen.ready++;
}

/* A worker connects to the master m1 of tls-master, which sends one list of
 * masters, and once the worker is ready perhaps another. */
static void run_named(const at_master *first, uint32_t nfirst, const at_master *later, uint32_t nlater) {
    static const at_client_handlers ch = { on_ready_quiet, on_message, on_down, on_fatal, on_named };
    nnamed = ready_when_named = 0;
    named[0]                  = 0;
    open_pair("tls-master", "tls-worker", AT_ROLE_WORKER, "node-1", &ch);
    at_server_set_masters(pair_server, first, nfirst); /* before the client's hello: it is not on the loop yet */

    for (int i = 0, sent = 0; i < 300; i++) {
        if (seen.ready && later && !sent++) {
            at_server_set_masters(pair_server, later, nlater);
        }
        turn();
    }
    close_pair();
}

static void test_named(void) {
    /* The master is found by the ID in its certificate, though the list has
     * another address for it than the one that was dialed; before the session
     * is ready. */
    at_master other_name[] = {
        { "m1", "master.example.com:7400", "10.0.0.2:7401", 1, 0 }
    };
    run_named(other_name, 1, NULL, 0);
    CHECK(nnamed == 1 && !strcmp(named, "10.0.0.2:7401") && ready_when_named == 0);

    /* Another master at the address that was dialed is not taken for it. */
    at_master stranger[] = {
        { "m9", ADDR, "10.0.0.9:7401", 1, 0 }
    };
    run_named(stranger, 1, NULL, 0);
    CHECK(seen.ready == 1 && nnamed == 0);

    /* It is named once a list has it. */
    at_master both[] = {
        stranger[0], { "m1", ADDR, "10.0.0.1:7401", 1, 0 }
    };
    run_named(stranger, 1, both, 2);
    CHECK(nnamed == 1 && !strcmp(named, "10.0.0.1:7401"));

    /* And again when its address changes, not when another master's does. */
    at_master moved[] = {
        { "m1", ADDR, "10.0.0.5:7401", 1, 0 }
    };
    run_named(both, 2, moved, 1);
    CHECK(nnamed == 2 && !strcmp(named, "10.0.0.5:7401"));
    at_master others[] = {
        { "m1", ADDR, "10.0.0.1:7401", 1, 0 },
        { "m9", ADDR, "10.0.0.8:7401", 1, 0 }
    };
    run_named(both, 2, others, 2);
    CHECK(nnamed == 1);
}

/* ---- a master whose certificate is blocked ---- */

#define KEPT "tls-instance.json"

static at_buf to_send; /* the blocks that the master sends a worker, or empty */

/* An admin blocks the certificates of m1, or undoes that. */
static void block_m1(at_buf *out, int blocked, uint64_t at) {
    uint8_t      signature[AT_MAX_SIGNATURE];
    at_buf       mine = { 0 };
    at_block     b    = { "test", "m1", (uint8_t)blocked, blocked ? at : 0, at, { 0 }, NULL, 0 };
    at_block_set s    = { &b, 1, NULL, 1 };
    CHECK(at_cert_read("tls-admin", &mine));
    at_cert cert = { mine.data, (uint32_t)mine.len };
    s.certs      = &cert;
    out->len     = 0;
    CHECK(at_block_sign(&b, &cert, "tls-admin", signature) && at_encode_block_set(out, &s) == AT_OK);
    at_buf_free(&mine);
}

/* As a leader does, it sends the blocks right after WELCOME. */
static void welcome_with_blocks(at_peer *p, uint64_t epoch, void *ctx) {
    on_hello(p, epoch, ctx);
    if (to_send.len) {
        CHECK(at_peer_send(p, AT_MSG_BLOCK_SET, 0, &to_send) == AT_OK);
    }
}

static void just_ready(at_client *c, void *ctx) {
    (void)c;
    (void)ctx;
    seen.ready++;
}

static void any_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)f;
    (void)ctx;
    seen.received++;
}

/* Lets a worker, with the blocks that it keeps, connect to m1 for a while. */
static void meet_m1(void) {
    static const at_server_handlers sh        = { welcome_with_blocks, on_peer_message, on_peer_close };
    static const at_client_handlers ch        = { just_ready, any_message, on_down, on_fatal, NULL };
    static const char *const        masters[] = { ADDR };
    memset(&seen, 0, sizeof seen);
    server_net          = make_net("tls-master");
    client_net          = make_net("tls-worker");
    pair_server         = at_server_start(server_net, ADDR, &sh, NULL);
    at_client_options o = { .masters = masters, .nmasters = 1, .id = "node-1", .role = AT_ROLE_WORKER, .instance_file = KEPT };
    CHECK(pair_server);
    at_server_set_instance(pair_server, 0xa1, 0, NULL);
    pair_client = at_client_start(client_net, &o, &ch, NULL);
    CHECK(pair_client);

    /* Once it has said hello, whatever follows does so at once. */
    for (int i = 0, after = 0; i < 400 && after < 60 && !seen.received; i++) {
        turn();
        after += seen.hellos > 0;
    }
    close_pair();
}

/* Reads what the worker keeps on disk. */
static void check_kept(uint64_t instance, const at_buf *blocks) {
    at_instance kept;
    char        why[256];
    CHECK(at_instance_load(&kept, KEPT, why, sizeof why) && kept.instance == instance);
    CHECK(kept.blocks.len == blocks->len && !memcmp(kept.blocks.data, blocks->data, blocks->len));
    at_instance_free(&kept);
}

static void test_blocked_master(void) {
    uint64_t    now    = (uint64_t)time(NULL);
    at_instance have   = { 0 };
    at_buf      blocks = { 0 };
    block_m1(&blocks, 1, now);
    CHECK(at_instance_set_blocks(&have, blocks.data, blocks.len) && at_instance_save(&have, KEPT));
    at_instance_free(&have);

    /* It is welcomed, but the master may not lead it, or tell it anything. */
    meet_m1();
    CHECK(seen.hellos >= 1 && !seen.ready && !seen.received && !seen.fatal);
    check_kept(0, &blocks);

    /* Sending the block, or none, does not help the master. */
    block_m1(&to_send, 1, now);
    meet_m1();
    CHECK(seen.hellos >= 1 && !seen.ready && !seen.received);
    check_kept(0, &blocks);

    /* An admin has undone it while the worker was away: it connects again at
     * once, and stays. */
    block_m1(&to_send, 0, now);
    meet_m1();
    CHECK(seen.hellos == 2 && seen.ready == 1 && seen.received == 1 && !seen.fatal);
    check_kept(0xa1, &to_send);
    at_buf_free(&blocks);
    at_buf_free(&to_send);
    remove(KEPT);
}

int main(void) {
    clean_up();
    test_certificates();
    test_master_name();
    test_roles();
    test_named();
    test_refused();
    test_signatures();
    test_passed_on();
    test_blocked_master();
    clean_up();
    puts("test_tls ok");
    return 0;
}
