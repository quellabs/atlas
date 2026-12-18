#include "check.h"
#include "core/cluster.h"
#include "core/lookup.h"
#include "core/util.h"

#include <stdlib.h>
#include <string.h>

#define GB (1ull << 30)

static at_cluster *c;
static int         node_events, task_events;

/* The indexes agree with the nodes and tasks. */
static void verify(const at_cluster *of) {
    const char *e = at_cluster_verify(of);
    if (e) {
        fprintf(stderr, "indexes: %s\n", e);
    }
    CHECK(!e);
}

static void on_node(const at_node *n, void *ctx) {
    (void)n;
    (void)ctx;
    node_events++;
}

static void on_task(const at_cluster_task *t, void *ctx) {
    (void)t;
    (void)ctx;
    task_events++;
}

static const char *volumes[]    = { "config", "data" }; /* of nodes that come up now */
static const char *attributes[] = { "rack=a" };
static uint32_t    nvolumes, nattributes;

static void up(const char *id, at_task_status *tasks, uint32_t n) {
    at_resources   total = { 4000, 8 * GB };
    at_node_report r     = { "linux", "amd64", total, tasks, n, volumes, nvolumes, "10.0.0.7", attributes, nattributes };
    at_cluster_node_up(c, id, &r);
    verify(c);
}

static void setup(void) {
    at_cluster_events e = { on_node, on_task, NULL };
    at_cluster_free(c);
    c = at_cluster_create(&e);
    up("n1", NULL, 0);
    up("n2", NULL, 0);
    uint64_t epoch;
    CHECK(at_fence_admit(c->fence, AT_ROLE_MANAGER, "web", 0, &epoch) == AT_OK && epoch == 1);
    node_events = task_events = 0;
}

static at_placement place(const char *node, const char *id, uint32_t cpu, uint64_t memory) {
    if (memory < AT_MIN_MEMORY) {
        memory = AT_MIN_MEMORY;
    }
    at_placement p = {
        node, { .id = id, .group = "g", .image = "nginx", .resources = { cpu, memory } }
    };
    return p;
}

static int keep; /* the ends of what is claimed now, until they are seen */

static at_claim_result claim_as(const char *owner, uint64_t epoch, uint64_t seq, at_placement *p, uint32_t n) {
    at_claim        m = { seq, p, NULL, n, 0 };
    at_claim_result r;
    at_cluster_claim(c, owner, epoch, &m, keep, &r);
    CHECK(r.seq == seq && r.message);
    verify(c);
    return r;
}

static int claim1(uint64_t seq, const char *node, const char *id, uint32_t cpu, uint64_t memory) {
    at_placement p = place(node, id, cpu, memory);
    return claim_as("web", 1, seq, &p, 1).code;
}

static void status(const char *node, const char *id, uint8_t state) {
    at_task_status s = {
        { "web", id },
        state,
        3,
        "why",
        AT_HEALTH_UNCHECKED
    };
    at_cluster_task_status(c, node, &s);
    verify(c);
}

static int state(const char *id) {
    const at_cluster_task *t = at_cluster_find_task(c, "web", id);
    return t ? t->state : 0;
}

static void test_resources(void) {
    setup();
    CHECK(claim1(1, "n1", "a", 3000, GB) == AT_CLAIM_ACCEPTED);
    CHECK(task_events == 1 && node_events == 1);
    CHECK(claim1(2, "n1", "b", 2000, GB) == AT_CLAIM_NO_FIT);       /* cpu */
    CHECK(claim1(3, "n1", "b", 500, 8 * GB) == AT_CLAIM_NO_FIT);    /* memory */
    CHECK(claim1(4, "n1", "b", 1000, 7 * GB) == AT_CLAIM_ACCEPTED); /* exactly full */
    CHECK(claim1(5, "n1", "d", 1, 1) == AT_CLAIM_NO_FIT);
    CHECK(claim1(6, "n2", "d", UINT32_MAX, UINT64_MAX) == AT_CLAIM_NO_FIT);
    CHECK(claim1(7, "n3", "d", 1, 1) == AT_CLAIM_UNKNOWN_NODE);
    /* Ending a task frees its share, once. */
    status("n1", "a", AT_TASK_EXITED);
    status("n1", "a", AT_TASK_EXITED);
    status("n1", "a", AT_TASK_FAILED);
    CHECK(state("a") == AT_TASK_EXITED);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 1000 && at_cluster_node(c, "n1")->used_memory == 7 * GB);
    /* An ID is never reused. */
    CHECK(claim1(8, "n2", "a", 1, 1) == AT_CLAIM_DUPLICATE);
}

static void test_all_or_nothing(void) {
    setup();
    at_placement    p[] = { place("n1", "a", 1000, GB), place("n2", "b", 1000, GB), place("n2", "d", 4000, GB) };
    at_claim_result r   = claim_as("web", 1, 1, p, 3);
    CHECK(r.code == AT_CLAIM_NO_FIT && r.index == 2);
    CHECK(c->ntasks == 0 && task_events == 0 && node_events == 0);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 0 && at_cluster_node(c, "n2")->used_memory == 0);
    p[2] = place("n1", "a", 1, 1); /* same ID twice in one claim */
    CHECK(claim_as("web", 1, 2, p, 3).code == AT_CLAIM_DUPLICATE && c->ntasks == 0);
    CHECK(claim_as("web", 1, 3, p, 2).code == AT_CLAIM_ACCEPTED && c->ntasks == 2);
}

static void test_retry(void) {
    setup();
    CHECK(claim1(1, "n1", "a", 1000, GB) == AT_CLAIM_ACCEPTED);
    CHECK(claim1(1, "n1", "a", 1000, GB) == AT_CLAIM_ACCEPTED); /* resent: no effect */
    CHECK(c->ntasks == 1 && at_cluster_node(c, "n1")->used_cpu == 1000 && task_events == 1);
    CHECK(claim1(2, "n1", "a", 1000, GB) == AT_CLAIM_DUPLICATE); /* another claim */
}

/* Tasks that people run (atlas execute) belong to AT_ADMIN_OWNER, which is not
 * fenced: their claims have epoch 0, and nobody says that their end was seen. */
static void test_people(void) {
    setup();
    at_placement p = place("n1", "x-1", 1000, GB);
    CHECK(claim_as(AT_ADMIN_OWNER, 0, 99, &p, 1).code == AT_CLAIM_ACCEPTED);
    CHECK(claim_as(AT_ADMIN_OWNER, 0, 99, &p, 1).code == AT_CLAIM_ACCEPTED); /* sent again: no effect */
    CHECK(c->ntasks == 1 && at_cluster_node(c, "n1")->used_cpu == 1000 && task_events == 1);
    CHECK(claim_as(AT_ADMIN_OWNER, 0, 100, &p, 1).code == AT_CLAIM_DUPLICATE); /* another claim */

    /* The same checks as for any claim. */
    at_placement big = place("n1", "x-2", 1, 8 * GB);
    CHECK(claim_as(AT_ADMIN_OWNER, 0, 101, &big, 1).code == AT_CLAIM_NO_FIT);
    at_placement nowhere = place("n9", "x-3", 1, 1);
    CHECK(claim_as(AT_ADMIN_OWNER, 0, 102, &nowhere, 1).code == AT_CLAIM_UNKNOWN_NODE);
    CHECK(c->ntasks == 1);

    /* Its end is not kept for anyone to see. */
    CHECK(!at_cluster_find_task(c, AT_ADMIN_OWNER, "x-1")->unseen);
}

static void test_fencing(void) {
    setup();
    uint64_t epoch;
    at_fence_admit(c->fence, AT_ROLE_MANAGER, "web", 0, &epoch);
    CHECK(epoch == 2 && claim1(1, "n1", "a", 1, 1) == AT_CLAIM_FENCED);
    at_placement p = place("n1", "a", 1, 1);
    CHECK(claim_as("web", 2, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    /* The admin is not fenced, and its IDs are its own. */
    CHECK(claim_as("cli", 0, 1, &p, 1).code == AT_CLAIM_ACCEPTED);

    /* A stop from before someone took over does not count. */
    at_task_ref a = { "web", "a" };
    CHECK(!at_cluster_task_stop(c, 1, &a) && !at_cluster_find_task(c, "web", "a")->stop);
    CHECK(at_cluster_task_stop(c, 2, &a) && at_cluster_find_task(c, "web", "a")->stop);
    at_task_ref cli = { "cli", "a" };
    CHECK(at_cluster_task_stop(c, 0, &cli));
}

static size_t taken(const char *node);

static at_placement place_http(const char *node, const char *id) {
    static at_port http = { 80, 8080, AT_TCP, 0 };
    at_placement   p    = place(node, id, 1, 1);
    p.task.ports        = &http;
    p.task.nports       = 1;
    return p;
}

/* Ports are free again once their task has ended, however that came about. */
static void test_freeing_ports(void) {
    setup();
    at_placement p = place_http("n1", "a");
    CHECK(claim_as("web", 1, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    p.node    = "n2";
    p.task.id = "b";
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_ACCEPTED);

    /* Not yet when it has only been asked to stop. */
    at_task_ref a = { "web", "a" };
    status("n1", "a", AT_TASK_RUNNING);
    CHECK(at_cluster_task_stop(c, 0, &a) && taken("n1") == 1);
    status("n1", "a", AT_TASK_EXITED);
    CHECK(taken("n1") == 0);

    /* The container was removed. */
    p.node    = "n1";
    p.task.id = "c";
    CHECK(claim_as("web", 1, 3, &p, 1).code == AT_CLAIM_ACCEPTED);
    status("n1", "c", AT_TASK_RUNNING);
    up("n1", NULL, 0);
    CHECK(state("c") == AT_TASK_LOST && taken("n1") == 0);

    /* The node is away, and then gone. */
    at_cluster_node_down(c, "n2");
    CHECK(taken("n2") == 1);
    at_cluster_node_lost(c, "n2");
    CHECK(taken("n2") == 0);
}

/* How many ports of a node are taken. They are in order, TCP first. */
static size_t taken(const char *node) {
    at_taken_port *ports;
    size_t         n = at_cluster_taken_ports(at_cluster_node(c, node), &ports);
    CHECK(n == 0 || ports[0].port == 80);
    CHECK(n < 2 || (ports[0].protocol == AT_TCP && ports[1].port == 80 && ports[1].protocol == AT_UDP));
    free(ports);
    return n;
}

static void test_ports(void) {
    setup();
    at_port      dns = { 80, 53, AT_UDP, 0 }, local = { 80, 8080, AT_TCP, 1 };
    at_placement p = place_http("n1", "a");
    CHECK(claim_as("web", 1, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    p.task.id = "b";
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_PORT_TAKEN);
    p.task.ports = &local; /* taken, also for this machine only */
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_PORT_TAKEN);
    p.task.ports = &dns; /* same number, other protocol */
    CHECK(claim_as("web", 1, 3, &p, 1).code == AT_CLAIM_ACCEPTED);
    p = place_http("n2", "d"); /* other node */
    CHECK(claim_as("web", 1, 4, &p, 1).code == AT_CLAIM_ACCEPTED);
    CHECK(taken("n1") == 2 && taken("n2") == 1);
    status("n1", "a", AT_TASK_FAILED); /* frees the port */
    CHECK(taken("n1") == 1 && taken("n2") == 1);
    p.node    = "n1";
    p.task.id = "e";
    CHECK(claim_as("web", 1, 5, &p, 1).code == AT_CLAIM_ACCEPTED);
    at_port twice[] = {
        { 90, 1, AT_TCP, 0 },
        { 90, 2, AT_TCP, 0 }
    };
    p.task.id     = "f";
    p.task.ports  = twice;
    p.task.nports = 2;
    CHECK(claim_as("web", 1, 6, &p, 1).code == AT_CLAIM_PORT_TAKEN);
}

static void test_volumes(void) {
    setup();
    at_mount m[] = {
        { "data",   "/a", 0 },
        { "config", "/b", 1 }
    };
    at_placement p = place("n1", "a", 1, 1);
    p.task.mounts  = m;
    p.task.nmounts = 2;
    CHECK(claim_as("web", 1, 1, &p, 1).code == AT_CLAIM_NO_VOLUME);
    nvolumes = 1; /* it comes back with one of them, and then with both */
    up("n1", NULL, 0);
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_NO_VOLUME);
    nvolumes = 2;
    up("n1", NULL, 0);
    CHECK(claim_as("web", 1, 3, &p, 1).code == AT_CLAIM_ACCEPTED);
    p.task.id = "b";
    CHECK(claim_as("web", 1, 4, &p, 1).code == AT_CLAIM_ACCEPTED); /* shared */
    nvolumes = 0;
    up("n1", NULL, 0);
    p.task.id = "c";
    CHECK(claim_as("web", 1, 5, &p, 1).code == AT_CLAIM_NO_VOLUME);
}

static void test_conditions(void) {
    setup();
    CHECK(claim1(1, "n1", "a", 1, 1) == AT_CLAIM_ACCEPTED);
    at_condition    k = { AT_IF_GROUP_ABSENT, "n1", "g" };
    at_placement    p = place("n1", "b", 1, 1);
    at_claim        m = { 2, &p, &k, 1, 1 };
    at_claim_result r;
    at_cluster_claim(c, "web", 1, &m, keep, &r);
    CHECK(r.code == AT_CLAIM_CONDITION);
    status("n1", "a", AT_TASK_EXITED); /* ended tasks don't count */
    at_cluster_claim(c, "web", 1, &m, keep, &r);
    CHECK(r.code == AT_CLAIM_ACCEPTED);
}

static void test_status(void) {
    setup();
    claim1(1, "n1", "a", 1, 1);
    status("n2", "a", AT_TASK_RUNNING); /* from the wrong node */
    CHECK(state("a") == AT_TASK_CLAIMED);
    status("n1", "a", AT_TASK_RUNNING);
    status("n1", "a", AT_TASK_STARTING); /* backwards */
    CHECK(state("a") == AT_TASK_RUNNING);
    at_task_ref stop   = { "web", "a" };
    int         events = task_events;
    CHECK(at_cluster_task_stop(c, 0, &stop)->stop == 1 && task_events == events + 1);
    CHECK(at_cluster_task_stop(c, 0, &stop) && task_events == events + 1); /* told once */
    status("n1", "a", AT_TASK_EXITED);
    CHECK(at_cluster_find_task(c, "web", "a")->exit_code == 3);
    CHECK(at_cluster_task_stop(c, 0, &stop) == NULL);
}

static void test_node_loss(void) {
    setup();
    claim1(1, "n1", "a", 1000, GB);
    claim1(2, "n2", "b", 1000, GB);
    status("n1", "a", AT_TASK_RUNNING);
    at_cluster_node_lost(c, "n1"); /* not down: ignored */
    CHECK(at_cluster_node(c, "n1")->status == AT_NODE_UP);
    at_cluster_node_down(c, "n1");
    CHECK(state("a") == AT_TASK_RUNNING); /* still running, as far as we know */
    CHECK(claim1(3, "n1", "d", 1, 1) == AT_CLAIM_UNKNOWN_NODE);
    at_cluster_node_lost(c, "n1");
    CHECK(state("a") == AT_TASK_LOST && state("b") == AT_TASK_CLAIMED);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 0);
    /* It returns with the task still running: too late. */
    at_task_status s = {
        { "web", "a" },
        AT_TASK_RUNNING,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
    up("n1", &s, 1);
    CHECK(state("a") == AT_TASK_LOST && at_cluster_node(c, "n1")->status == AT_NODE_UP);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 0);
}

/* A person says that a machine is gone: only while it is not connected. */
static void test_node_removal(void) {
    setup();
    claim1(1, "n1", "a", 1000, GB);
    status("n1", "a", AT_TASK_RUNNING);
    CHECK(!at_cluster_remove_node(c, "n1") && !at_cluster_remove_node(c, "n9"));
    at_cluster_node_down(c, "n1");
    CHECK(at_cluster_remove_node(c, "n1"));
    CHECK(!at_cluster_remove_node(c, "n1")); /* once */
    CHECK(state("a") == AT_TASK_LOST && !strcmp(at_cluster_find_task(c, "web", "a")->message, "the node was removed"));
    CHECK(at_cluster_node(c, "n1")->status == AT_NODE_REMOVED && at_cluster_node(c, "n1")->used_cpu == 0);
    CHECK(claim1(2, "n1", "b", 1, 1) == AT_CLAIM_UNKNOWN_NODE);

    /* It comes back: the task stays lost, and is kept to tell it so. */
    up("n1", NULL, 0);
    CHECK(at_cluster_node(c, "n1")->status == AT_NODE_UP && state("a") == AT_TASK_LOST);
}

static void health(const char *id, uint8_t task_state, uint8_t h) {
    at_task_status s = {
        { "web", id },
        task_state,
        0,
        "",
        h
    };
    at_cluster_task_status(c, "n1", &s);
    verify(c);
}

static void test_health(void) {
    setup();
    claim1(1, "n1", "a", 1, 1);
    const at_cluster_task *a = at_cluster_find_task(c, "web", "a");
    health("a", AT_TASK_RUNNING, AT_HEALTH_UNKNOWN);
    CHECK(a->health == AT_HEALTH_UNKNOWN && task_events == 2); /* the claim, and this */
    health("a", AT_TASK_RUNNING, AT_HEALTH_UNKNOWN);
    CHECK(task_events == 2);
    health("a", AT_TASK_RUNNING, AT_HEALTH_BAD);
    CHECK(a->health == AT_HEALTH_BAD && a->state == AT_TASK_RUNNING && task_events == 3);
    health("a", AT_TASK_EXITED, AT_HEALTH_BAD);
    health("a", AT_TASK_EXITED, AT_HEALTH_GOOD);
    CHECK(a->health == AT_HEALTH_BAD && task_events == 4); /* that is how it ended */
}

static void test_report(void) {
    setup();
    claim1(1, "n1", "a", 1, 1);
    claim1(2, "n1", "b", 1, 1);
    claim1(3, "n1", "d", 1, 1);
    status("n1", "a", AT_TASK_RUNNING);
    status("n1", "b", AT_TASK_RUNNING);
    at_cluster_node_down(c, "n1");
    at_task_status s = {
        { "web", "a" },
        AT_TASK_EXITED,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
    up("n1", &s, 1);
    CHECK(state("a") == AT_TASK_EXITED);  /* caught up */
    CHECK(state("b") == AT_TASK_LOST);    /* vanished */
    CHECK(state("d") == AT_TASK_CLAIMED); /* never got there; sent again */
}

static void run_and_end(uint64_t seq, const char *node, const char *id) {
    CHECK(claim1(seq, node, id, 1, 1) == AT_CLAIM_ACCEPTED);
    status(node, id, AT_TASK_RUNNING);
    status(node, id, AT_TASK_EXITED);
}

static int known(const char *id) {
    return at_cluster_find_task(c, "web", id) != NULL;
}

static void recover(void) {
    at_recovery r     = { "prod", 1, 2, 1, { 0 }, 0, NULL, 0 };
    at_chain    chain = { &r, 1 };
    at_buf      b     = { 0 };
    CHECK(at_encode_chain(&b, &chain) == AT_OK && at_cluster_recover(c, b.data, b.len));
    CHECK(!at_cluster_recover(c, b.data, b.len)); /* not a longer chain */
    at_buf_free(&b);
}

static const uint8_t der[] = { 1, 2, 3 }, der2[] = { 4, 5 }; /* certificates; the state does not check them */

static void block_by(const char *id, int blocked, uint64_t until, const uint8_t *cert, size_t len) {
    at_block      b    = { "prod", id, (uint8_t)blocked, blocked ? until : 0, 6, { 0 }, NULL, 0 };
    at_block_info info = { id, (uint8_t)blocked, until, "alice", 5, 6 };
    at_cert       who  = { cert, (uint32_t)len };
    at_cluster_block(c, &info, &b, &who);
}

static void block(const char *id, int blocked, uint64_t until) {
    block_by(id, blocked, until, der, sizeof der);
}

static void copy_to(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    CHECK(at_cluster_load(ctx, kind, id, num, data, len));
    verify(ctx);
}

static void test_adopting(void) {
    setup();
    at_placement p     = place("n3", "a", 500, GB);
    at_adopt     start = {
        { "web", p.task },
        "m1",
        7
    };
    at_task_status s = {
        { "web", "a" },
        AT_TASK_RUNNING,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
    const at_node *n;

    /* A cluster that was never recovered takes over nothing. */
    at_cluster_adopt(c, "n3", &start);
    CHECK(!state("a") && !at_cluster_node(c, "n3"));

    /* After a recovery no node has joined, and claims are refused. */
    recover();
    CHECK(c->recovering && c->chain.n == 1 && at_cluster_node(c, "n1")->status == AT_NODE_DOWN && !at_cluster_node(c, "n1")->joined);
    CHECK(claim1(1, "n2", "b", 100, GB) == AT_CLAIM_RECOVERING);
    c->recovering = 0;
    up("n1", NULL, 0);
    at_cluster_adopt(c, "n1", &start); /* it has joined, so it cannot have more */
    CHECK(!state("a") && at_cluster_node(c, "n1")->joined);

    /* Before the node has joined nothing can be placed there. */
    at_cluster_adopt(c, "n3", &start);
    at_cluster_adopt(c, "n3", &start);
    CHECK(!at_cluster_node(c, "n3")->joined && state("a") == AT_TASK_RUNNING && c->ntasks == 1);
    CHECK(claim1(1, "n3", "b", 100, GB) == AT_CLAIM_UNKNOWN_NODE);
    CHECK(claim1(2, "n1", "a", 100, GB) == AT_CLAIM_DUPLICATE);

    /* Another node cannot take it. */
    at_cluster_adopt(c, "n4", &start);
    CHECK(c->ntasks == 1 && !at_cluster_node(c, "n4"));

    up("n3", &s, 1);
    n = at_cluster_node(c, "n3");
    CHECK(n->joined && n->status == AT_NODE_UP && n->used_cpu == 500 && n->used_memory == GB);
    CHECK(state("a") == AT_TASK_RUNNING && at_cluster_find_task(c, "web", "a")->unseen);

    /* Who signed its proof is kept; when that master is blocked, it is in doubt. */
    const at_cluster_task *t = at_cluster_find_task(c, "web", "a");
    CHECK(!strcmp(t->by, "m1") && t->by_made == 7 && t->taken_over && !at_cluster_doubtful(c, t));
    block("m1", 1, 7);
    CHECK(at_cluster_doubtful(c, t));

    /* One that had ended already. */
    start.start.task.id = "e";
    at_cluster_adopt(c, "n4", &start);
    s.task.id = "e";
    s.state   = AT_TASK_EXITED;
    up("n4", &s, 1);
    CHECK(state("e") == AT_TASK_EXITED && at_cluster_find_task(c, "web", "e")->ended && at_cluster_node(c, "n4")->used_cpu == 0);

    /* One whose container has gone meanwhile. */
    start.start.task.id = "g";
    at_cluster_adopt(c, "n5", &start);
    up("n5", NULL, 0);
    CHECK(state("g") == AT_TASK_LOST && at_cluster_node(c, "n5")->used_cpu == 0);

    /* A node that cannot show where its containers come from waits, and its tasks stay. */
    start.start.task.id = "u";
    at_cluster_adopt(c, "n6", &start);
    at_node_report report = {
        "linux", "amd64", { 1000, GB },
          NULL, 0, NULL, 0, "", NULL, 0
    };
    at_cluster_node_unverified(c, "n6", &report);
    n = at_cluster_node(c, "n6");
    CHECK(n->status == AT_NODE_UNVERIFIED && !n->joined && state("u") == AT_TASK_RUNNING);
    CHECK(claim1(3, "n6", "b", 100, GB) == AT_CLAIM_UNKNOWN_NODE);

    /* An admin trusts it until it joins. That is saved. */
    at_cluster_trust(c, "n6", "alice");
    at_cluster_events e    = { on_node, on_task, NULL };
    at_cluster       *copy = at_cluster_create(&e);
    at_cluster_save(c, copy_to, copy);
    CHECK(!strcmp(at_cluster_node(copy, "n6")->trusted_by, "alice") && at_cluster_node(copy, "n6")->status == AT_NODE_UNVERIFIED);
    CHECK(!strcmp(at_cluster_find_task(copy, "web", "a")->by, "m1") && at_cluster_find_task(copy, "web", "a")->by_made == 7);
    CHECK(at_cluster_find_task(copy, "web", "a")->taken_over);
    at_cluster_free(copy);
    up("n6", NULL, 0);
    CHECK(!n->trusted_by[0] && n->status == AT_NODE_UP);

    /* One that is unverified can be removed. */
    at_cluster_node_unverified(c, "n7", &report);
    CHECK(at_cluster_remove_node(c, "n7") && at_cluster_node(c, "n7")->status == AT_NODE_REMOVED);
}

static void test_forgetting(void) {
    uint64_t seq = 1;
    char     id[32];
    setup();
    claim1(seq++, "n1", "long", 1, 1);
    claim1(seq++, "n2", "away", 1, 1);
    claim1(seq++, "n2", "back", 1, 1);
    status("n1", "long", AT_TASK_RUNNING);
    status("n2", "away", AT_TASK_RUNNING);
    status("n2", "back", AT_TASK_RUNNING);
    at_cluster_node_down(c, "n2");
    at_cluster_node_lost(c, "n2");
    for (int i = 0; i < AT_KEEP_PER_GROUP + 5; i++) {
        snprintf(id, sizeof id, "t%d", i);
        run_and_end(seq++, "n1", id);
    }
    CHECK(!known("t0") && !known("t4") && known("t5") && known("t24") && known("long"));
    CHECK(at_cluster_node(c, "n1")->used_cpu == 1);

    /* It is not when a task started that counts, but when it ended. */
    status("n1", "long", AT_TASK_EXITED);
    CHECK(known("long") && !known("t5") && known("t6"));

    /* The lost ones may still be running there. Once the node says they are
     * not, they count like the others. */
    CHECK(known("away") && known("back") && state("away") == AT_TASK_LOST);
    at_task_ref    ref = { "web", "back" };
    at_task_status s   = { ref, AT_TASK_RUNNING, 0, "", 0 };
    up("n2", &s, 1);
    CHECK(!known("t6") && known("t7") && known("away") && known("back"));
    status("n2", "back", AT_TASK_EXITED);
    CHECK(!known("t7") && state("back") == AT_TASK_LOST);
    for (int i = 0; i < AT_KEEP_PER_GROUP; i++) {
        snprintf(id, sizeof id, "u%d", i);
        run_and_end(seq++, "n1", id);
    }
    CHECK(!known("away") && !known("back") && !known("long") && c->ntasks == AT_KEEP_PER_GROUP);

    /* A report of many ended tasks at once. */
    at_task_status many[64];
    char           ids[64][8];
    for (int i = 0; i < 64; i++) {
        snprintf(ids[i], sizeof ids[i], "v%d", i);
        CHECK(claim1(seq++, "n1", ids[i], 1, 1) == AT_CLAIM_ACCEPTED);
        status("n1", ids[i], AT_TASK_RUNNING);
        at_task_ref r = { "web", ids[i] };
        many[i]       = (at_task_status){ r, AT_TASK_EXITED, 0, "", 0 };
    }
    up("n1", many, 32); /* and the other half has disappeared */
    CHECK(c->ntasks == AT_KEEP_PER_GROUP && at_cluster_node(c, "n1")->used_cpu == 0);

    /* Other groups have their own share, up to a limit. */
    for (int i = 0; i < AT_KEEP_ENDED + 10; i++) {
        char group[32];
        snprintf(id, sizeof id, "w%d", i);
        snprintf(group, sizeof group, "g%d", i);
        at_placement p = place("n1", id, 1, 1);
        p.task.group   = group;
        CHECK(claim_as("web", 1, seq++, &p, 1).code == AT_CLAIM_ACCEPTED);
        status("n1", id, AT_TASK_FAILED);
    }
    CHECK(c->ntasks == AT_KEEP_ENDED && !known("w9") && known("w10"));
}

static void seen(uint64_t epoch, const char *id) {
    at_task_ref ref = { "web", id };
    at_cluster_task_seen(c, epoch, &ref);
    verify(c);
}

static void test_blocks(void) {
    setup();
    CHECK(!at_cluster_is_blocked(c, "n1", 0));
    block("n1", 1, 100);
    CHECK(at_cluster_is_blocked(c, "n1", 99) && at_cluster_is_blocked(c, "n1", 100) && !at_cluster_is_blocked(c, "n1", 101) && !at_cluster_is_blocked(c, "n2", 1));

    /* It never goes back, not even after it was undone. */
    block("n1", 1, 50);
    CHECK(at_cluster_is_blocked(c, "n1", 100));
    block("n1", 0, 0);
    CHECK(!at_cluster_is_blocked(c, "n1", 1) && at_cluster_find_block(c, "n1")->until == 100);
    block("n1", 1, 60);
    CHECK(at_cluster_is_blocked(c, "n1", 100) && !at_cluster_is_blocked(c, "n1", 101) && c->nblocks == 4);

    /* It is saved, with who did it. */
    at_cluster_events e    = { on_node, on_task, NULL };
    at_cluster       *copy = at_cluster_create(&e);
    at_cluster_save(c, copy_to, copy);
    CHECK(strcmp(at_cluster_node(copy, "n1")->address, "10.0.0.7") == 0);
    CHECK(copy->nblocks == 4 && at_cluster_is_blocked(copy, "n1", 100) && !copy->blocks[2].blocked);
    CHECK(strcmp(copy->blocks[2].by, "alice") == 0 && copy->blocks[2].by_made == 5 && copy->blocks[2].at == 6);
    CHECK(copy->ncerts == 1 && copy->certs[0].len == 3);
    at_cluster_free(copy);

    /* Workers keep the last one for each ID, with the certificate of who signed it. */
    block_by("n3", 1, 70, der2, sizeof der2);
    at_arena     arena = { 0 };
    at_block_set set;
    at_cluster_block_set(c, &arena, &set);
    CHECK(set.nblocks == 2 && set.blocks[0].until == 60 && !strcmp(set.blocks[1].id, "n3") && set.ncerts == 2 && set.certs[1].len == 2);
    free(set.blocks);
    free(set.certs);
    at_arena_free(&arena);

    /* What counts is kept, whatever is done after it. */
    for (int i = 0; i < AT_MAX_BLOCKS + 10; i++) {
        block("n2", i % 2, 10);
    }
    CHECK(at_cluster_count_blocks(c) == 3 && c->nblocks == AT_MAX_BLOCKS && at_cluster_is_blocked(c, "n1", 100) && at_cluster_is_blocked(c, "n2", 10));
}

static void test_managers(void) {
    at_manager_info info;
    setup();
    CHECK(!at_cluster_manager(c, "web", &info) && !at_cluster_manager(c, "none", &info));
    at_cluster_set_document(c, "web", (const uint8_t *)"x", 1);
    CHECK(at_cluster_manager(c, "web", &info) && !info.ntasks);
    at_cluster_set_document(c, "other", (const uint8_t *)"z", 1);

    keep = 1;
    run_and_end(1, "n1", "done");
    CHECK(claim1(2, "n1", "a", 500, GB) == AT_CLAIM_ACCEPTED && claim1(3, "n2", "b", 500, GB) == AT_CLAIM_ACCEPTED && claim1(4, "n2", "lost", 500, GB) == AT_CLAIM_ACCEPTED);
    status("n2", "lost", AT_TASK_LOST);
    at_placement p = place("n1", "a", 100, GB);
    uint64_t     epoch;
    at_fence_admit(c->fence, AT_ROLE_MANAGER, "other", 0, &epoch);
    CHECK(claim_as("other", epoch, 5, &p, 1).code == AT_CLAIM_ACCEPTED);
    CHECK(at_cluster_manager(c, "web", &info) && info.ntasks == 2 && info.used.cpu_milli == 1000 && info.used.memory == 2 * GB);

    /* Its tasks are to stop; those of another are not. */
    size_t n = c->ntasks;
    CHECK(at_cluster_remove_manager(c, "web") == 2 && !known("done") && !known("lost") && c->ntasks == n - 2);
    CHECK(at_cluster_find_task(c, "web", "a")->stop && at_cluster_find_task(c, "web", "b")->stop && !at_cluster_find_task(c, "other", "a")->stop);
    CHECK(!at_cluster_document(c, "web") && at_cluster_document(c, "other")->data[0] == 'z');
    CHECK(at_fence_removed(c->fence, AT_ROLE_MANAGER, "web") && !at_fence_removed(c->fence, AT_ROLE_MANAGER, "other"));

    /* An old instance is fenced off; and there is nothing left to see. */
    CHECK(claim1(6, "n1", "c", 1, 1) == AT_CLAIM_FENCED && at_cluster_manager(c, "web", &info) && info.ntasks == 2);
    status("n1", "a", AT_TASK_EXITED);
    status("n2", "b", AT_TASK_EXITED);
    CHECK(!at_cluster_manager(c, "web", &info) && at_cluster_remove_manager(c, "web") == 0 && !known("a"));

    /* It is saved as removed, and is no longer once it is let in again. */
    const uint8_t removed[2] = { AT_ROLE_MANAGER, 1 }, wrong[2] = { AT_ROLE_MANAGER, 2 };
    CHECK(at_cluster_load(c, AT_SAVED_EPOCH, "gone", 3, removed, 2) && at_fence_removed(c->fence, AT_ROLE_MANAGER, "gone"));
    CHECK(!at_cluster_load(c, AT_SAVED_EPOCH, "odd", 3, wrong, 2) && !at_cluster_load(c, AT_SAVED_EPOCH, "odd", 3, removed, 1));
    CHECK(at_fence_admit(c->fence, AT_ROLE_MANAGER, "web", 0, &epoch) == AT_OK && !at_fence_removed(c->fence, AT_ROLE_MANAGER, "web"));
    keep = 0;
}

static void test_seeing(void) {
    uint64_t seq = 1000, epoch;
    char     id[32];
    setup();
    keep = 1;
    run_and_end(1, "n1", "job");
    for (int i = 0; i < AT_KEEP_PER_GROUP + 5; i++) {
        snprintf(id, sizeof id, "t%d", i);
        run_and_end(seq++, "n1", id);
    }

    /* Nothing is forgotten; so a claim that is sent again runs nothing twice. */
    CHECK(c->ntasks == AT_KEEP_PER_GROUP + 6 && claim1(1, "n1", "job", 1, 1) == AT_CLAIM_ACCEPTED && state("job") == AT_TASK_EXITED);

    /* What has been seen is kept as long as any other. */
    seen(1, "job");
    CHECK(known("job"));
    for (int i = 0; i < AT_KEEP_PER_GROUP; i++) {
        snprintf(id, sizeof id, "t%d", i);
        seen(1, id);
        seen(1, id);
    }
    CHECK(!known("job") && known("t0") && c->ntasks == AT_KEEP_PER_GROUP + 5);

    /* One that was replaced has nothing to say; and it has to have ended. */
    at_fence_admit(c->fence, AT_ROLE_MANAGER, "web", 0, &epoch);
    seen(1, "t20");
    CHECK(at_cluster_find_task(c, "web", "t20")->unseen && known("t0"));
    seen(2, "t20");
    CHECK(!at_cluster_find_task(c, "web", "t20")->unseen && !known("t0"));
    at_placement p = place("n1", "busy", 1, 1);
    CHECK(claim_as("web", 2, seq++, &p, 1).code == AT_CLAIM_ACCEPTED);
    seen(2, "busy");
    CHECK(at_cluster_find_task(c, "web", "busy")->unseen);
    seen(2, "none");

    /* A lost one may be seen before its node confirms the end. */
    p = place("n2", "away", 1, 1);
    CHECK(claim_as("web", 2, seq++, &p, 1).code == AT_CLAIM_ACCEPTED);
    status("n2", "away", AT_TASK_RUNNING);
    at_cluster_node_down(c, "n2");
    at_cluster_node_lost(c, "n2");
    seen(2, "away");
    CHECK(known("away") && !at_cluster_find_task(c, "web", "away")->ended && known("t1"));
    up("n2", NULL, 0);
    CHECK(known("away") && at_cluster_find_task(c, "web", "away")->ended && !known("t1"));

    /* There is a limit to what one owner can leave. */
    setup();
    for (int i = 0; i < AT_KEEP_UNSEEN; i++) {
        snprintf(id, sizeof id, "m%d", i);
        run_and_end(seq++, "n1", id);
    }
    CHECK(claim1(seq, "n1", "more", 1, 1) == AT_CLAIM_UNSEEN && !known("more"));
    CHECK(claim1(seq - 1, "n1", id, 1, 1) == AT_CLAIM_ACCEPTED); /* a repeat */
    p = place("n1", "theirs", 1, 1);
    CHECK(claim_as("cli", 0, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    seen(1, id);
    CHECK(claim1(seq, "n1", "more", 1, 1) == AT_CLAIM_ACCEPTED);
    keep = 0;
}

/* ---- snapshots ---- */

typedef struct {
    int      kind;
    char     id[AT_ID_MAX + 1];
    uint64_t num;
    uint8_t  data[512];
    size_t   len;
} part;

typedef struct {
    part   parts[64];
    size_t n;
} snapshot;

static void on_part(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    snapshot *s = ctx;
    part     *p = &s->parts[s->n++];
    CHECK(s->n <= 64 && len <= sizeof p->data);
    p->kind = kind;
    p->num  = num;
    p->len  = len;
    snprintf(p->id, sizeof p->id, "%s", id);
    if (len) {
        memcpy(p->data, data, len);
    }
}

static void reload(snapshot *before, snapshot *after) {
    at_cluster_events e = { on_node, on_task, NULL };
    at_cluster_save(c, on_part, before);
    at_cluster_free(c);
    c = at_cluster_create(&e);
    for (size_t i = 0; i < before->n; i++) {
        const part *q = &before->parts[i];
        CHECK(at_cluster_load(c, q->kind, q->id, q->num, q->data, q->len));
    }
    verify(c);
    at_cluster_save(c, on_part, after);
    CHECK(before->n == after->n && memcmp(before, after, sizeof *before) == 0);
}

static void test_snapshot(void) {
    static snapshot before, after;
    setup();
    nvolumes    = 2;
    nattributes = 1;
    up("n1", NULL, 0);
    nvolumes        = 0;
    nattributes     = 0;
    at_placement p  = place("n1", "ports", 100, GB);
    at_port      ps = { 80, 8080, AT_TCP, 0 };
    const char  *a  = "-x";
    p.task.ports    = &ps;
    p.task.nports   = 1;
    p.task.args     = &a;
    p.task.nargs    = 1;
    CHECK(claim_as("web", 1, 7, &p, 1).code == AT_CLAIM_ACCEPTED);
    claim1(8, "n1", "ended", 500, GB);
    keep = 1;
    claim1(9, "n2", "lost", 500, GB);
    keep = 0;
    claim1(10, "n1", "stopping", 500, GB);
    status("n1", "ended", AT_TASK_FAILED);
    at_cluster_node_down(c, "n2");
    at_cluster_node_lost(c, "n2");
    at_task_ref stop = { "web", "stopping" };
    CHECK(at_cluster_task_stop(c, 0, &stop));
    at_cluster_set_document(c, "web", (const uint8_t *)"a longer one", 12);
    at_cluster_set_document(c, "db", (const uint8_t *)"x", 1);
    at_cluster_set_document(c, "web", (const uint8_t *)"{}", 2);
    c->revision = 99;
    at_cluster_set_version(c, AT_STATE_VERSION);

    /* Loading and saving it again gives the same. */
    reload(&before, &after);

    /* And everything still works. */
    const at_stored_document *d = at_cluster_document(c, "web");
    CHECK(c->ndocuments == 2 && d && d->len == 2 && !memcmp(d->data, "{}", 2) && !at_cluster_document(c, "none"));
    CHECK(at_cluster_node(c, "n1")->nvolumes == 2 && !strcmp(at_cluster_node(c, "n1")->volumes[1], "data"));
    CHECK(at_cluster_node(c, "n1")->nattributes == 1 && !strcmp(at_cluster_node(c, "n1")->attributes[0], "rack=a"));
    const at_cluster_task *t = at_cluster_find_task(c, "web", "stopping");
    CHECK(t && t->stop && c->revision == 99 && c->version == AT_STATE_VERSION && before.parts[0].kind == AT_SAVED_VERSION);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 600 && at_cluster_node(c, "n1")->used_memory == 2 * GB);
    CHECK(at_cluster_node(c, "n2")->used_cpu == 0 && at_cluster_node(c, "n2")->status == AT_NODE_LOST);
    CHECK(at_cluster_find_task(c, "web", "ended")->ended && !at_cluster_find_task(c, "web", "lost")->ended);
    CHECK(at_cluster_find_task(c, "web", "lost")->unseen && !at_cluster_find_task(c, "web", "ended")->unseen);
    CHECK(claim_as("web", 1, 7, &p, 1).code == AT_CLAIM_ACCEPTED); /* a repeat */
    CHECK(claim_as("web", 2, 11, &p, 1).code == AT_CLAIM_FENCED);
    p.task.id = "ports2";
    CHECK(claim_as("web", 1, 12, &p, 1).code == AT_CLAIM_PORT_TAKEN);

    /* What is not valid is refused. */
    CHECK(!at_cluster_load(c, AT_SAVED_JOINED, "none", 0, NULL, 0) && !at_cluster_load(c, AT_SAVED_CHAIN, "", 0, (const uint8_t *)"x", 1));
    CHECK(!at_cluster_load(c, 99, "", 0, NULL, 0) && !at_cluster_load(c, AT_SAVED_TASK, "", 0, NULL, 0));
    CHECK(!at_cluster_load(c, AT_SAVED_NODE, "", 0, NULL, 0) && !at_cluster_load(c, AT_SAVED_EPOCH, "x", 1, NULL, 0));
    for (size_t i = 0; i < before.n; i++) {
        const part *q = &before.parts[i];
        if (q->kind == AT_SAVED_NODE || q->kind == AT_SAVED_TASK) {
            CHECK(!at_cluster_load(c, q->kind, q->id, q->num, q->data, q->len)); /* it is there already */
        }
    }
}

static void test_saving_recovery(void) {
    static snapshot before, after;
    setup();
    recover();
    up("n1", NULL, 0);
    reload(&before, &after);
    CHECK(c->chain.n == 1 && c->chain.statements[0].instance == 2 && !strcmp(c->chain.statements[0].cluster, "prod"));
    CHECK(c->recovering && at_cluster_node(c, "n1")->joined && !at_cluster_node(c, "n2")->joined);
    CHECK(claim1(1, "n1", "a", 100, GB) == AT_CLAIM_RECOVERING);
}

/* ---- lookups ---- */

static int parses(const char *url, const char *name, const char *manager) {
    char n[AT_ID_MAX + 1], m[AT_ID_MAX + 1];
    return at_lookup_parse(url, n, m) && strcmp(n, name) == 0 && strcmp(m, manager) == 0;
}

static void test_lookup_urls(void) {
    char n[AT_ID_MAX + 1], m[AT_ID_MAX + 1];
    CHECK(parses("/api/v1/lookup/db", "db", ""));
    CHECK(parses("/api/v1/lookup/db?manager=staging", "db", "staging"));
    CHECK(!at_lookup_parse("/api/v1/lookup/", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookup/DB", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookup/db/x", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookup/db?manager=", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookup/db?other=x", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookup/db?manager=a&x=1", n, m));
    CHECK(!at_lookup_parse("/api/v1/lookups/db", n, m));
}

/* A copy of the group g of web, on n1, with a port that others can reach and
 * one that only its machine can. */
static void run_copy(uint64_t seq, const char *id, const char *node) {
    static at_port ports[] = {
        { 5432, 5432, AT_TCP, 0 },
        { 9000, 9000, AT_TCP, 1 }
    };
    at_placement p = place(node, id, 1, 1);
    p.task.ports   = ports;
    p.task.nports  = 2;
    CHECK(claim_as("web", 1, seq, &p, 1).code == AT_CLAIM_ACCEPTED);
    status(node, id, AT_TASK_RUNNING);
}

static size_t found(const char *name, const char *manager, int result) {
    at_lookup l;
    at_lookup_find(c, name, manager, &l);
    size_t n = l.result == result ? l.ncopies : 99;
    at_lookup_free(&l);
    return n;
}

static void test_lookup(void) {
    setup();
    CHECK(found("g", "", AT_LOOKUP_UNKNOWN) == 0);
    run_copy(1, "a", "n1");
    run_copy(2, "b", "n2");
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 2 && found("g", "web", AT_LOOKUP_FOUND) == 2);
    CHECK(found("g", "other", AT_LOOKUP_UNKNOWN) == 0 && found("h", "", AT_LOOKUP_UNKNOWN) == 0);

    /* Only those that can be reached count. */
    health("a", AT_TASK_RUNNING, AT_HEALTH_BAD);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 1);
    health("a", AT_TASK_RUNNING, AT_HEALTH_UNKNOWN);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 1);
    health("a", AT_TASK_RUNNING, AT_HEALTH_GOOD);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 2);
    at_task_ref b = { "web", "b" };
    CHECK(at_cluster_task_stop(c, 1, &b));
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 1);
    at_cluster_node_down(c, "n1");
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 0);
}

static void test_lookup_ports(void) {
    setup();
    run_copy(1, "a", "n1");
    at_lookup l;
    at_lookup_find(c, "g", "", &l);
    CHECK(l.ncopies == 1 && !strcmp(l.copies[0]->node->address, "10.0.0.7"));
    CHECK(at_lookup_port_public(&l.copies[0]->spec.task.ports[0]) && !at_lookup_port_public(&l.copies[0]->spec.task.ports[1]));
    at_lookup_free(&l);

    /* With only a port for its own machine, or none, it cannot be reached. */
    static at_port local = { 7000, 7000, AT_TCP, 1 };
    at_placement   p     = place("n2", "c", 1, 1);
    p.task.ports         = &local;
    p.task.nports        = 1;
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_ACCEPTED);
    status("n2", "c", AT_TASK_RUNNING);
    p = place("n2", "d", 1, 1);
    CHECK(claim_as("web", 1, 3, &p, 1).code == AT_CLAIM_ACCEPTED);
    status("n2", "d", AT_TASK_RUNNING);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 1);

    /* Nor on a node without an address. */
    at_resources   total = { 4000, 8 * GB };
    at_node_report r     = { "linux", "amd64", total, NULL, 0, NULL, 0, "", NULL, 0 };
    at_cluster_node_up(c, "n1", &r);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 0);
}

/* Two managers with the same name need one to be named. */
static void test_lookup_two_managers(void) {
    setup();
    run_copy(1, "a", "n1");
    uint64_t epoch;
    at_fence_admit(c->fence, AT_ROLE_MANAGER, "staging", 0, &epoch);
    at_placement p = place("n2", "b", 1, 1);
    CHECK(claim_as("staging", epoch, 1, &p, 1).code == AT_CLAIM_ACCEPTED);

    at_lookup l;
    at_lookup_find(c, "g", "", &l);
    CHECK(l.result == AT_LOOKUP_AMBIGUOUS && l.nowners == 2 && !l.copies);
    at_lookup_free(&l);
    CHECK(found("g", "web", AT_LOOKUP_FOUND) == 1 && found("g", "staging", AT_LOOKUP_FOUND) == 0);

    /* One whose tasks have all ended no longer has the name. */
    at_task_status s = {
        { "staging", "b" },
        AT_TASK_EXITED,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
    at_cluster_task_status(c, "n2", &s);
    CHECK(found("g", "", AT_LOOKUP_FOUND) == 1);
}

/* ---- the order of what is told ---- */

static char told[16][8]; /* the tasks that were told of, in order */
static int  ntold;

static void on_told(const at_cluster_task *t, void *ctx) {
    (void)ctx;
    CHECK(ntold < 16);
    snprintf(told[ntold++], sizeof told[0], "%s", t->spec.task.id);
}

/* Tasks are told of in the order in which they were claimed, as the cluster's
 * array has them, whatever was forgotten in between; a node's tasks that are
 * gone, the last first. */
static void test_order(void) {
    setup();
    at_cluster_events e = { on_node, on_told, NULL };
    c->events           = e;
    const char *ids[]   = { "a", "b", "x", "c", "d" };
    for (int i = 0; i < 5; i++) {
        CHECK(claim1((uint64_t)i + 1, i == 2 ? "n2" : "n1", ids[i], 1, 1) == AT_CLAIM_ACCEPTED);
        status(i == 2 ? "n2" : "n1", ids[i], AT_TASK_RUNNING);
    }
    status("n1", "b", AT_TASK_EXITED); /* told of, and not again */
    CHECK(claim1(6, "n1", "e", 1, 1) == AT_CLAIM_ACCEPTED);
    status("n1", "e", AT_TASK_RUNNING);

    ntold = 0;
    at_cluster_node_down(c, "n1");
    at_cluster_node_lost(c, "n1");
    CHECK(ntold == 4 && !strcmp(told[0], "a") && !strcmp(told[1], "c") && !strcmp(told[2], "d") && !strcmp(told[3], "e"));
    verify(c);

    /* The container disappeared: those that are gone go the other way round. */
    ntold = 0;
    up("n2", NULL, 0);
    CHECK(ntold == 1 && !strcmp(told[0], "x"));
    for (int i = 0; i < 3; i++) {
        char id[8];
        snprintf(id, sizeof id, "y%d", i);
        CHECK(claim1(10 + (uint64_t)i, "n2", id, 1, 1) == AT_CLAIM_ACCEPTED);
        status("n2", id, AT_TASK_RUNNING);
    }
    ntold = 0;
    up("n2", NULL, 0);
    CHECK(ntold == 3 && !strcmp(told[0], "y2") && !strcmp(told[1], "y1") && !strcmp(told[2], "y0"));
    c->events.task_changed = on_task;
}

/* ---- the indexes, under changes in any order ---- */

static uint64_t          random_state;
static const char *const rnodes[] = { "r0", "r1", "r2", "r3", "r4" };
static const char *const owners[] = { "web", "batch", AT_ADMIN_OWNER };
static uint64_t          epochs[3], next_id, next_seq;

/* A number below n, from xorshift64, so that a run can be repeated. */
static uint32_t rnd(uint32_t n) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)(random_state % n);
}

static int owner_of(const char *owner) {
    for (int i = 0; i < 3; i++) {
        if (!strcmp(owners[i], owner)) {
            return i;
        }
    }
    CHECK(0);
    return 0;
}

static void random_claim(void) {
    int          o = (int)rnd(3);
    uint32_t     n = 1 + rnd(3);
    char         ids[3][24], group[8];
    at_port      ports[3];
    at_placement p[3];
    snprintf(group, sizeof group, "g%u", rnd(100));
    for (uint32_t i = 0; i < n; i++) {
        snprintf(ids[i], sizeof ids[i], "t%llu", (unsigned long long)next_id++);
        p[i]            = place(rnodes[rnd(5)], ids[i], 1, 1);
        p[i].task.group = group;
        if (rnd(4) == 0) {
            ports[i]         = (at_port){ 80, 8000 + (uint16_t)rnd(3), AT_TCP, 0 };
            p[i].task.ports  = &ports[i];
            p[i].task.nports = 1;
        }
    }

    /* Sometimes an ID that is in use, or a condition. */
    if (rnd(10) == 0 && c->ntasks) {
        p[0].task.id = c->tasks[rnd((uint32_t)c->ntasks)]->spec.task.id;
    }
    at_condition    k = { AT_IF_GROUP_ABSENT, rnodes[rnd(5)], group };
    at_claim        m = { next_seq++, p, &k, n, rnd(4) == 0 };
    at_claim_result r;
    at_cluster_claim(c, owners[o], epochs[o], &m, o != 2 && rnd(4) == 0, &r);
}

/* What a task's node, or another, says of it. */
static void random_status(void) {
    static const uint8_t states[] = { AT_TASK_STARTING, AT_TASK_RUNNING, AT_TASK_RUNNING, AT_TASK_EXITED, AT_TASK_FAILED, AT_TASK_LOST };
    if (!c->ntasks) {
        return;
    }
    const at_cluster_task *t = c->tasks[rnd((uint32_t)c->ntasks)];
    char                   owner[AT_ID_MAX + 1], id[AT_ID_MAX + 1], node[AT_ID_MAX + 1];
    snprintf(owner, sizeof owner, "%s", t->spec.owner);
    snprintf(id, sizeof id, "%s", t->spec.task.id);
    snprintf(node, sizeof node, "%s", rnd(8) ? t->node->id : rnodes[rnd(5)]);
    at_task_status s = {
        { owner, id },
        states[rnd(6)],
        0,
        "",
        (uint8_t)rnd(3)
    };
    at_cluster_task_status(c, node, &s);
}

/* A manager stops a task, or says that it has seen its end. */
static void random_stop_or_seen(void) {
    if (!c->ntasks) {
        return;
    }
    const at_cluster_task *t = c->tasks[rnd((uint32_t)c->ntasks)];
    char                   owner[AT_ID_MAX + 1], id[AT_ID_MAX + 1];
    snprintf(owner, sizeof owner, "%s", t->spec.owner);
    snprintf(id, sizeof id, "%s", t->spec.task.id);
    at_task_ref ref = { owner, id };
    if (rnd(3) == 0) {
        at_cluster_task_stop(c, epochs[owner_of(owner)], &ref);
        return;
    }
    at_cluster_task_seen(c, epochs[owner_of(owner)], &ref);
}

/* A node reports some of its tasks, running or ended; the rest are gone. */
static void random_up(const char *node) {
    at_task_status *s                          = at_xcalloc(c->ntasks + 1, sizeof *s);
    char            (*names)[2][AT_ID_MAX + 1] = at_xcalloc(c->ntasks + 1, sizeof *names);
    uint32_t        k                          = 0;
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        if (strcmp(t->node->id, node) != 0 || rnd(3) == 0) {
            continue;
        }
        snprintf(names[k][0], sizeof names[k][0], "%s", t->spec.owner);
        snprintf(names[k][1], sizeof names[k][1], "%s", t->spec.task.id);
        s[k] = (at_task_status){
            { names[k][0], names[k][1] },
            rnd(4) ? AT_TASK_RUNNING : AT_TASK_EXITED,
            0,
            "",
            AT_HEALTH_UNCHECKED
        };
        k++;
    }
    at_node_report r = {
        "linux", "amd64", { 1000000, 1024 * GB },
          s, k, NULL, 0, "10.0.0.9", NULL, 0
    };
    at_cluster_node_up(c, node, &r);
    free(s);
    free(names);
}

static void random_node(void) {
    const char *id = rnodes[rnd(5)];
    switch (rnd(6)) {
    case 0:
        at_cluster_node_down(c, id);
        break;
    case 1:
        at_cluster_node_lost(c, id);
        break;
    case 2:
        at_cluster_remove_node(c, id);
        break;
    default:
        random_up(id);
    }
}

/* A manager is removed, or another instance of it takes over. */
static void random_manager(void) {
    int o = (int)rnd(2);
    if (rnd(2)) {
        at_cluster_remove_manager(c, owners[o]);
    }
    CHECK(at_fence_admit(c->fence, AT_ROLE_MANAGER, owners[o], 0, &epochs[o]) == AT_OK);
}

/* The cluster is recovered, and nodes that have not joined yet have tasks
 * that are taken over. */
static void random_recover(uint32_t generation) {
    at_recovery r[2] = {
        { "prod", 1, 2, 1, { 0 }, 0, NULL, 0 },
        { "prod", 2, 3, 2, { 0 }, 0, NULL, 0 }
    };
    at_chain chain = { r, generation };
    at_buf   b     = { 0 };
    CHECK(at_encode_chain(&b, &chain) == AT_OK && at_cluster_recover(c, b.data, b.len));
    at_buf_free(&b);
    for (int i = 0; i < 8; i++) {
        char id[24];
        snprintf(id, sizeof id, "a%llu", (unsigned long long)next_id++);
        at_placement p = place(rnodes[rnd(5)], id, 1, 1);
        at_adopt     a = {
            { owners[rnd(3)], p.task },
            "m1",
            7
        };
        at_cluster_adopt(c, p.node, &a);
    }
    c->recovering = 0;
}

static void add_part(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    uint64_t head[3] = { (uint64_t)kind, num, len };
    at_buf_add(ctx, head, sizeof head);
    at_buf_add(ctx, id, strlen(id) + 1);
    if (len) {
        at_buf_add(ctx, data, len);
    }
}

/* A copy loaded from what was saved has the same indexes, and saves the same. */
static void check_reload(void) {
    at_cluster_events e    = { on_node, on_task, NULL };
    at_cluster       *copy = at_cluster_create(&e);
    at_buf            a = { 0 }, b = { 0 };
    at_cluster_save(c, copy_to, copy);
    at_cluster_save(c, add_part, &a);
    at_cluster_save(copy, add_part, &b);
    CHECK(a.len == b.len && memcmp(a.data, b.data, a.len) == 0);
    at_buf_free(&a);
    at_buf_free(&b);
    at_cluster_free(copy);
}

/* Runs changes of every kind, checking the indexes after each, and saves
 * what it ends with.
 * @return  the most tasks that might be forgotten at once */
static size_t run_random(uint64_t seed, int steps, at_buf *out) {
    size_t most = 0;
    setup();
    random_state = seed;
    next_id      = 0;
    next_seq     = 1;
    epochs[0]    = 1;
    CHECK(at_fence_admit(c->fence, AT_ROLE_MANAGER, "batch", 0, &epochs[1]) == AT_OK);
    epochs[2] = 0;
    for (int i = 0; i < 5; i++) {
        random_up(rnodes[i]);
    }

    for (int step = 1; step <= steps; step++) {
        uint32_t r = rnd(100);
        if (step == steps / 3 || step == 2 * steps / 3) {
            random_recover(step == steps / 3 ? 1 : 2);
        } else if (r < 35) {
            random_claim();
        } else if (r < 65) {
            random_status();
        } else if (r < 80) {
            random_stop_or_seen();
        } else if (r < 98) {
            random_node();
        } else {
            random_manager();
        }
        verify(c);
        CHECK(c->forgettable_all.n <= AT_KEEP_ENDED);
        most = c->forgettable_all.n > most ? c->forgettable_all.n : most;
        if (step % 500 == 0) {
            check_reload();
        }
    }
    at_cluster_save(c, add_part, out);
    return most;
}

/* The same changes in the same order give the same state; and a long run
 * reaches the limit of all ended tasks that are kept. */
static void test_random(void) {
    at_buf a = { 0 }, b = { 0 };
    run_random(0x9e3779b97f4a7c15ull, 3000, &a);
    run_random(0x9e3779b97f4a7c15ull, 3000, &b);
    CHECK(a.len == b.len && memcmp(a.data, b.data, a.len) == 0);
    at_buf_free(&a);
    at_buf_free(&b);
    CHECK(run_random(42, 14000, &a) == AT_KEEP_ENDED);
    at_buf_free(&a);
}

int main(void) {
    test_resources();
    test_all_or_nothing();
    test_retry();
    test_people();
    test_fencing();
    test_ports();
    test_freeing_ports();
    test_volumes();
    test_conditions();
    test_status();
    test_node_loss();
    test_node_removal();
    test_health();
    test_report();
    test_adopting();
    test_forgetting();
    test_seeing();
    test_blocks();
    test_managers();
    test_snapshot();
    test_saving_recovery();
    test_lookup_urls();
    test_lookup();
    test_lookup_ports();
    test_lookup_two_managers();
    test_order();
    test_random();
    at_cluster_free(c);
    puts("test_cluster ok");
    return 0;
}
