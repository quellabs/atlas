#include "atlas/session.h"
#include "atlas/state.h"
#include "check.h"
#include "net/instance.h"

#include <stdio.h>
#include <string.h>
#include <uv.h>

#define ADDR  "127.0.0.1:17410"
#define ADDR2 "127.0.0.1:17411"

/* Every test runs a master and its clients on one loop. */

typedef struct {
    at_client *client;
    int        ready, down, fatal, messages;
    uint64_t   epoch;
    int        stop_on_ready;
} cli;

static at_net    *net;
static at_server *server, *server2;
static at_fence  *fence;
static cli        a, b;
static uv_timer_t end_timer, step_timer;

static struct {
    int      hellos, closes, messages;
    int      reject_first; /* reject this many hellos as "no leader yet" */
    int      redirect;     /* the first server sends everyone to the second */
    int      defer;        /* leave hellos unanswered */
    int      busy;         /* turn away those that stand by */
    at_peer *last;         /* most recent hello */
    at_peer *accepted;     /* most recently accepted */
    char     from[64];     /* sender of the last message */
    uint64_t from_epoch;
    int      accepted_by;
    int      with_blocks[8]; /* of each hello: whether it brought the client's blocks */
} m;

static void on_hello(at_peer *p, uint64_t epoch, void *ctx) {
    int which = ctx ? 2 : 1;
    if (m.hellos < 8) {
        m.with_blocks[m.hellos] = at_peer_with_blocks(p);
    }
    m.hellos++;
    m.last = p;
    if (m.defer) {
        return;
    }
    if (m.busy && at_peer_standby(p)) {
        at_peer_reject(p, AT_REJECT_BUSY, NULL, "busy");
    } else if (m.redirect && which == 1) {
        at_peer_reject(p, AT_REJECT_NOT_LEADER, ADDR2, NULL);
    } else if (m.reject_first > 0) {
        m.reject_first--;
        at_peer_reject(p, AT_REJECT_NOT_LEADER, NULL, NULL);
    } else {
        uint64_t granted;
        int      r = at_fence_admit(fence, at_peer_role(p), at_peer_id(p), epoch, &granted);
        if (r == AT_ERR_FENCED) {
            at_peer_reject(p, AT_REJECT_FENCED, NULL, "old epoch");
            return;
        }
        CHECK(r == AT_OK && at_peer_accept(p, granted) == AT_OK);
        m.accepted_by = which;
        m.accepted    = p;
    }
}

static void on_peer_message(at_peer *p, const at_frame *f, void *ctx) {
    (void)ctx;
    m.messages++;
    strcpy(m.from, at_peer_id(p));
    m.from_epoch = at_peer_epoch(p);
    CHECK(at_fence_current(fence, at_peer_role(p), at_peer_id(p), at_peer_epoch(p)));
    if (f->type == AT_MSG_CLAIM) {
        at_arena arena = { 0 };
        at_claim claim;
        CHECK(at_decode_claim(&arena, f->data, f->len, &claim) == AT_OK);
        CHECK(claim.nplacements == 1 && !strcmp(claim.placements[0].task.image, "nginx"));
        at_claim_result result = { claim.seq, 1, AT_CLAIM_ACCEPTED, 0, NULL };
        at_buf          buf    = { 0 };
        CHECK(at_encode_claim_result(&buf, &result) == AT_OK);
        CHECK(at_peer_send(p, AT_MSG_CLAIM_RESULT, f->request_id, &buf) == AT_OK);
        at_buf_free(&buf);
        at_arena_free(&arena);
    }
}

static void on_peer_close(at_peer *p, int reason, void *ctx) {
    (void)reason;
    (void)ctx;
    m.closes++;
    if (m.last == p) {
        m.last = NULL;
    }
}

static const at_server_handlers server_handlers = { on_hello, on_peer_message, on_peer_close };

static void send_claim(at_client *c) {
    at_placement p = {
        "node-1", { .id = "t1", .image = "nginx", .resources = { 100, AT_MIN_MEMORY } }
    };
    at_claim claim = { .seq = 9, .placements = &p, .nplacements = 1 };
    at_buf   buf   = { 0 };
    CHECK(at_encode_claim(&buf, &claim) == AT_OK);
    at_client_send(c, AT_MSG_CLAIM, 77, &buf);
    at_buf_free(&buf);
}

static void on_ready(at_client *c, void *ctx) {
    cli *x = ctx;
    x->ready++;
    x->epoch = at_client_epoch(c);
    if (x->stop_on_ready) {
        at_client_stop(c);
    }
}

static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    cli *x = ctx;
    x->messages++;
    CHECK(f->type == AT_MSG_CLAIM_RESULT && f->request_id == 77);
}

static void on_down(at_client *c, int reason, void *ctx) {
    (void)reason;
    CHECK(at_client_send(c, AT_MSG_CLAIM, 0, &(at_buf){ 0 }) == AT_ERR_NOT_OPEN);
    ((cli *)ctx)->down++;
}

static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    cli *x = ctx;
    CHECK(x->fatal == 0 && message);
    x->fatal = code;
}

static const at_client_handlers client_handlers = { on_ready, on_message, on_down, on_fatal, NULL };

static int         standby;       /* of clients that start now */
static const char *instance_file; /* of clients that start now */

static void start(cli *x, uint64_t epoch) {
    static const char *const masters[] = { ADDR };
    at_client_options        o         = { .masters = masters, .nmasters = 1, .id = "web", .role = AT_ROLE_MANAGER, .epoch = epoch, .standby = standby, .instance_file = instance_file };
    x->client                          = at_client_start(net, &o, &client_handlers, x);
    CHECK(x->client);
}

static void setup(void) {
    memset(&m, 0, sizeof m);
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    net   = at_net_create(NULL);
    fence = at_fence_create();
    CHECK(net && fence);
    server  = at_server_start(net, ADDR, &server_handlers, NULL);
    server2 = at_server_start(net, ADDR2, &server_handlers, &m);
    CHECK(server && server2);
    uv_timer_init(at_net_loop(net), &end_timer);
    uv_timer_init(at_net_loop(net), &step_timer);
}

static cli before_a, before_b; /* as they were just before shutdown */
static int closes_before;

static void on_end(uv_timer_t *t) {
    (void)t;
    before_a      = a;
    before_b      = b;
    closes_before = m.closes;
    at_net_stop(net);
}

static void finish(uint64_t ms) {
    uv_timer_start(&end_timer, on_end, ms, 0);
    at_net_run(net);
    uv_close((uv_handle_t *)&end_timer, NULL);
    uv_close((uv_handle_t *)&step_timer, NULL);
    if (a.client) {
        at_client_stop(a.client);
    }
    if (b.client) {
        at_client_stop(b.client);
    }
    at_net_destroy(net);
    at_client_free(a.client);
    at_client_free(b.client);
    at_server_free(server);
    at_server_free(server2);
    at_fence_free(fence);
    CHECK(m.closes == m.hellos); /* on_close exactly once per on_hello */
}

static void step_claim(uv_timer_t *t) {
    (void)t;
    send_claim(a.client);
}

static void test_claim(void) {
    setup();
    start(&a, 0);
    uv_timer_start(&step_timer, step_claim, 300, 0);
    finish(600);
    CHECK(before_a.ready == 1 && before_a.epoch == 1 && before_a.messages == 1);
    CHECK(m.messages == 1 && !strcmp(m.from, "web") && m.from_epoch == 1);
    CHECK(before_a.down == 0 && before_a.fatal == 0);
}

static void step_reject_busy(uv_timer_t *t) {
    (void)t;
    m.busy = 0;
    at_peer_reject(m.accepted, AT_REJECT_BUSY, NULL, "busy");
}

/* A second instance takes over. The first must be told, and nothing it sends
 * afterwards may arrive, even from the same moment. */
static void step_takeover(uv_timer_t *t) {
    (void)t;
    start(&b, 0);
    uv_timer_start(&step_timer, step_claim, 1, 1); /* a keeps claiming */
}

static void test_fencing(void) {
    setup();
    start(&a, 0);
    uv_timer_start(&step_timer, step_takeover, 300, 0);
    finish(1000);
    CHECK(before_a.down == 1 && before_a.fatal == AT_REJECT_FENCED);
    CHECK(before_b.ready == 1 && before_b.epoch == 2 && before_b.fatal == 0 && before_b.down == 0);
    /* on_peer_message checked that no claim came from a fenced epoch. */
}

/* One that stands by does not give up: not when another takes over, and not
 * when the master says that another is there. */
static void step_busy(uv_timer_t *t) {
    (void)t;
    standby = 0;
    m.busy  = 1;
    start(&b, 0);
    uv_timer_start(&step_timer, step_reject_busy, 100, 0);
}

static void test_standby(void) {
    setup();
    standby = 1;
    start(&a, 0);
    uv_timer_start(&step_timer, step_busy, 300, 0);
    finish(3000);
    CHECK(before_a.fatal == 0 && before_a.down == 1 && before_a.ready == 2 && before_a.epoch == 3);
    CHECK(before_b.fatal == AT_REJECT_BUSY && before_b.epoch == 2);
}

/* An instance that wakes up after the takeover is refused. */
static void step_stale(uv_timer_t *t) {
    (void)t;
    start(&b, 1);
}

static void test_stale_epoch(void) {
    setup();
    uint64_t e;
    at_fence_admit(fence, AT_ROLE_MANAGER, "web", 0, &e);
    start(&a, 0);
    uv_timer_start(&step_timer, step_stale, 300, 0);
    finish(1000);
    CHECK(before_a.epoch == 2 && before_a.down == 0);
    CHECK(before_b.fatal == AT_REJECT_FENCED && before_b.ready == 0);
}

/* Losing the connection is not a takeover: the epoch stays. */
static void step_reject(uv_timer_t *t) {
    (void)t;
    at_peer_reject(m.last, AT_REJECT_NOT_LEADER, NULL, NULL);
}

static void test_reconnect(void) {
    setup();
    start(&a, 0);
    uv_timer_start(&step_timer, step_reject, 300, 0);
    finish(2000);
    CHECK(before_a.ready == 2 && before_a.down == 1 && before_a.epoch == 1 && before_a.fatal == 0);
}

/* The same instance is back before the master noticed it was gone. */
static void test_half_open(void) {
    setup();
    start(&a, 0);
    uv_timer_start(&step_timer, step_stale, 300, 0); /* b resumes epoch 1 */
    b.stop_on_ready = 1;
    finish(400);
    CHECK(before_b.ready == 1 && before_b.epoch == 1);
    CHECK(before_a.fatal == 0);
}

static void test_redirect(void) {
    setup();
    m.redirect = 1;
    start(&a, 0);
    finish(300); /* at once, without backing off */
    CHECK(before_a.ready == 1 && m.accepted_by == 2 && m.hellos == 2);

    /* A master that names the leader is no sign that none leads. */
    CHECK(!m.with_blocks[0] && !m.with_blocks[1]);
}

static void test_no_leader_yet(void) {
    setup();
    m.reject_first = 3;
    start(&a, 0);
    finish(8000); /* backoff: at most 0.5 + 1 + 2 s */
    CHECK(before_a.ready == 1 && before_a.fatal == 0 && m.hellos == 4);

    /* The first hello does not bring the blocks; every one after "no master
     * leads" does, until a master welcomes us. */
    CHECK(!m.with_blocks[0] && m.with_blocks[1] && m.with_blocks[2] && m.with_blocks[3]);
}

/* The master may answer later, as it must once Raft is involved. */
static void step_accept(uv_timer_t *t) {
    (void)t;
    CHECK(m.last && at_peer_accept(m.last, 5) == AT_OK);
}

static void test_deferred_accept(void) {
    setup();
    m.defer = 1;
    start(&a, 0);
    uv_timer_start(&step_timer, step_accept, 500, 0);
    finish(1000);
    CHECK(before_a.ready == 1 && before_a.epoch == 5);
}

static void step_stop_a(uv_timer_t *t) {
    (void)t;
    at_client_stop(a.client);
}

static void test_gone_before_accept(void) {
    setup();
    m.defer = 1;
    start(&a, 0);
    uv_timer_start(&step_timer, step_stop_a, 300, 0);
    finish(800);
    CHECK(m.hellos == 1 && closes_before == 1 && m.last == NULL && before_a.ready == 0);
}

/* Connections that never become sessions stay invisible to the application. */
static int raw_mode, raw_closed, raw_rejects;

static void raw_open(at_conn *c, void *ctx) {
    (void)ctx;
    at_buf buf = { 0 };
    if (raw_mode == 1) {
        at_send(c, AT_MSG_CLAIM, 0, "x", 1); /* no hello */
    }
    if (raw_mode == 2) { /* too large */
        static uint8_t big[8192];
        at_send(c, AT_MSG_HELLO, 0, big, sizeof big);
    }
    if (raw_mode == 3) {
        at_send(c, AT_MSG_HELLO, 0, "junk", 4);
    }
    if (raw_mode == 4) { /* another version */
        at_hello h = { AT_ROLE_WORKER, "n", 0, 0, 0, { 0 }, 0, 0, 0, NULL, 0, 0, 0, 0, { 0 } };
        CHECK(at_encode_hello(&buf, &h) == AT_OK);
        buf.data[5]++;
        at_send(c, AT_MSG_HELLO, 0, buf.data, buf.len);
    }
    at_buf_free(&buf);
}

static void raw_frame(at_conn *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    at_arena  arena = { 0 };
    at_reject r;
    CHECK(f->type == AT_MSG_REJECT && at_decode_reject(&arena, f->data, f->len, &r) == AT_OK);
    CHECK(r.code == AT_REJECT_VERSION);
    at_arena_free(&arena);
    raw_rejects++;
}

static void raw_close(at_conn *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    if (reason != AT_CLOSE_SHUTDOWN) {
        raw_closed++;
    }
}

static void test_bad_handshakes(void) {
    at_handlers h = { raw_open, raw_frame, raw_close };
    for (raw_mode = 0; raw_mode <= 4; raw_mode++) {
        raw_closed = raw_rejects = 0;
        setup();
        CHECK(at_dial(net, ADDR, &h, NULL) == AT_OK);
        finish(raw_mode == 0 ? 7000 : 500); /* mode 0 is silent: 5 s deadline */
        CHECK(raw_closed == 1 && raw_rejects == (raw_mode == 4));
        CHECK(m.hellos == 0);
    }
}

/* A master from before refuses a language that it does not know. */
static int old_hellos;

static void old_frame(at_conn *c, const at_frame *f, void *ctx) {
    (void)ctx;
    at_arena   arena = { 0 };
    at_buf     buf   = { 0 };
    at_hello   hello;
    at_reject  no  = { AT_REJECT_VERSION, NULL, "too new" };
    at_welcome yes = { 7, AT_STATE_VERSION, 0, 0, NULL, 0, NULL, 0 };
    CHECK(f->type == AT_MSG_HELLO && at_decode_hello(&arena, f->data, f->len, &hello) == AT_OK);
    old_hellos++;
    if (hello.version > AT_PROTOCOL_OLDEST) {
        CHECK(at_encode_reject(&buf, &no) == AT_OK && at_send(c, AT_MSG_REJECT, 0, buf.data, buf.len) == AT_OK);
        at_close_flush(c);
    } else {
        CHECK(at_encode_welcome(&buf, &yes) == AT_OK && at_send(c, AT_MSG_WELCOME, 0, buf.data, buf.len) == AT_OK);
    }
    at_buf_free(&buf);
    at_arena_free(&arena);
}

static void test_old_master(void) {
    static const char *const masters[] = { "127.0.0.1:17412" };
    at_handlers              h         = { NULL, old_frame, NULL };
    at_client_options        o         = { .masters = masters, .nmasters = 1, .id = "web", .role = AT_ROLE_WORKER };
    setup();
    CHECK(at_listen(net, masters[0], &h, NULL) == AT_OK);
    a.client = at_client_start(net, &o, &client_handlers, &a);
    finish(300); /* at once, without backing off */
    CHECK(before_a.ready == 1 && before_a.epoch == 7 && before_a.fatal == 0);
    CHECK(old_hellos == 1 + AT_PROTOCOL_VERSION - AT_PROTOCOL_OLDEST);
}

static void test_options(void) {
    setup();
    const char *const good[] = { ADDR }, *const bad[] = { "localhost:1" };
    at_client_options o = { .masters = bad, .nmasters = 1, .id = "web", .role = AT_ROLE_WORKER };
    CHECK(!at_client_start(net, &o, &client_handlers, &a));
    o.masters = good;
    o.id      = "Web";
    CHECK(!at_client_start(net, &o, &client_handlers, &a));
    o.id   = "web";
    o.role = 0;
    CHECK(!at_client_start(net, &o, &client_handlers, &a));
    CHECK(!at_server_start(net, "nope", &server_handlers, NULL));
    finish(10);
}

static void check_kept(uint64_t instance, uint32_t nmasters) {
    at_instance kept;
    char        why[256];
    CHECK(at_instance_load(&kept, "session-instance.json", why, sizeof why) && kept.instance == instance && kept.nmasters == nmasters);
    CHECK(!strcmp(kept.masters[0], ADDR) && (nmasters < 2 || !strcmp(kept.masters[1], ADDR2)));
    at_instance_free(&kept);
}

/* The master now leads another instance, as one made with --new-cluster
 * again, and tells of other masters. */
static void step_other_instance(uv_timer_t *t) {
    (void)t;
    check_kept(0xa1, 2);
    at_peer_reject(m.accepted, AT_REJECT_NOT_LEADER, NULL, NULL);
    at_server_set_instance(server, 0xb2, 0, NULL);
    at_server_set_masters(server, &(at_master){ "m9", "127.0.0.1:17499", "", 1, 0 }, 1);
}

/* The masters change while the client is connected. */
static void step_new_list(uv_timer_t *t) {
    at_master both[] = {
        { "m1", ADDR,  "", 1, 0 },
        { "m2", ADDR2, "", 1, 0 }
    };
    CHECK(a.ready == 1);
    check_kept(0xa1, 1);
    at_server_set_masters(server, both, 2);
    uv_timer_start(t, step_other_instance, 300, 0);
}

static void test_instances(void) {
    remove("session-instance.json");
    setup();
    at_server_set_instance(server, 0xa1, 0, NULL);
    at_server_set_masters(server, &(at_master){ "m1", ADDR, "", 1, 0 }, 1);
    instance_file = "session-instance.json";
    start(&a, 0);
    instance_file = NULL;
    uv_timer_start(&step_timer, step_new_list, 300, 0);
    finish(3000);

    /* It keeps trying, as the right master may come back, but is not led,
     * and nothing that the other one said is kept. */
    CHECK(before_a.ready == 1 && before_a.down == 1 && before_a.fatal == 0 && m.hellos >= 3);
    check_kept(0xa1, 2);
    remove("session-instance.json");
}

/* ---- where the master that we are connected to is reached ---- */

static char masters_api[8][64]; /* what on_master said, in turn */
static int  nmasters_api, ready_then;

static void on_master(at_client *c, const char *api, void *ctx) {
    (void)c;
    if (nmasters_api < 8) {
        snprintf(masters_api[nmasters_api], sizeof masters_api[0], "%s", api);
    }
    nmasters_api++;
    ready_then = ((cli *)ctx)->ready;
}

static const at_client_handlers api_handlers = { on_ready, on_message, on_down, on_fatal, on_master };

static void start_api(cli *x) {
    static const char *const masters[] = { ADDR };
    at_client_options        o         = { .masters = masters, .nmasters = 1, .id = "node-1", .role = AT_ROLE_WORKER };
    x->client                          = at_client_start(net, &o, &api_handlers, x);
    CHECK(x->client);
}

static at_master two[] = {
    { "m1", ADDR,  "10.0.0.1:7401", 1, 0 },
    { "m2", ADDR2, "10.0.0.2:7401", 1, 0 }
};

/* Its address changes, and then only another master does. */
static void step_api(uv_timer_t *t) {
    static int step;
    if (step++ == 0) {
        CHECK(nmasters_api == 1 && !strcmp(masters_api[0], "10.0.0.1:7401") && ready_then == 0);
        at_master moved[] = {
            { "m1", ADDR, "10.0.0.9:7401", 1, 0 },
            two[1]
        };
        at_server_set_masters(server, moved, 2);
        uv_timer_start(t, step_api, 300, 0);
        return;
    }
    CHECK(nmasters_api == 2 && !strcmp(masters_api[1], "10.0.0.9:7401"));
    at_master other[] = {
        { "m1", ADDR,  "10.0.0.9:7401", 1, 0 },
        { "m2", ADDR2, "10.0.0.8:7401", 1, 0 }
    };
    at_server_set_masters(server, other, 2);
}

static void test_master_api(void) {
    /* Said at once, before the session is ready; again only when it changes. */
    setup();
    nmasters_api = 0;
    at_server_set_masters(server, two, 2);
    start_api(&a);
    uv_timer_start(&step_timer, step_api, 300, 0);
    finish(1000);
    CHECK(nmasters_api == 2);

    /* Sent on to another master, it says where that one is. */
    setup();
    nmasters_api = 0;
    m.redirect   = 1;
    at_server_set_masters(server2, two, 2);
    start_api(&a);
    finish(300);
    CHECK(m.accepted_by == 2 && nmasters_api == 1 && !strcmp(masters_api[0], "10.0.0.2:7401"));

    /* Not if the list does not have the address that it connected to. */
    setup();
    nmasters_api = 0;
    at_server_set_masters(server, &(at_master){ "m9", "127.0.0.1:17499", "10.0.0.9:7401", 1, 0 }, 1);
    start_api(&a);
    finish(300);
    CHECK(before_a.ready == 1 && nmasters_api == 0);
}

int main(void) {
    test_options();
    test_claim();
    test_fencing();
    test_standby();
    test_stale_epoch();
    test_reconnect();
    test_half_open();
    test_redirect();
    test_no_leader_yet();
    test_deferred_accept();
    test_gone_before_accept();
    test_bad_handshakes();
    test_old_master();
    test_instances();
    test_master_api();
    puts("test_session ok");
    return 0;
}
