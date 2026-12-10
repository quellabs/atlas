#include "check.h"
#include "core/cluster.h"

#include <string.h>

#define GB (1ull << 30)

static at_cluster *c;
static int         node_events, task_events;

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

static void up(const char *id, at_task_status *tasks, uint32_t n) {
    at_resources   total = { 4000, 8 * GB };
    at_node_report r     = { "linux", "amd64", total, tasks, n };
    at_cluster_node_up(c, id, &r);
}

static void setup(void) {
    at_cluster_events e = { on_node, on_task, NULL };
    at_cluster_free(c);
    c = at_cluster_create(&e);
    up("n1", NULL, 0);
    up("n2", NULL, 0);
    uint64_t epoch;
    CHECK(at_fence_admit(c->fence, AT_ROLE_SCHEDULER, "web", 0, &epoch) == AT_OK && epoch == 1);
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

static at_claim_result claim_as(const char *owner, uint64_t epoch, uint64_t seq, at_placement *p, uint32_t n) {
    at_claim        m = { seq, p, NULL, n, 0 };
    at_claim_result r;
    at_cluster_claim(c, owner, epoch, &m, &r);
    CHECK(r.seq == seq && r.message);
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
        "why"
    };
    at_cluster_task_status(c, node, &s);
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

static void test_fencing(void) {
    setup();
    uint64_t epoch;
    at_fence_admit(c->fence, AT_ROLE_SCHEDULER, "web", 0, &epoch);
    CHECK(epoch == 2 && claim1(1, "n1", "a", 1, 1) == AT_CLAIM_FENCED);
    at_placement p = place("n1", "a", 1, 1);
    CHECK(claim_as("web", 2, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    /* The admin is not fenced, and its IDs are its own. */
    CHECK(claim_as("cli", 0, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
}

static void test_ports(void) {
    setup();
    at_port      http = { 80, 8080, AT_TCP }, dns = { 80, 53, AT_UDP };
    at_placement p = place("n1", "a", 1, 1);
    p.task.ports   = &http;
    p.task.nports  = 1;
    CHECK(claim_as("web", 1, 1, &p, 1).code == AT_CLAIM_ACCEPTED);
    p.task.id = "b";
    CHECK(claim_as("web", 1, 2, &p, 1).code == AT_CLAIM_NO_FIT);
    p.task.ports = &dns; /* same number, other protocol */
    CHECK(claim_as("web", 1, 3, &p, 1).code == AT_CLAIM_ACCEPTED);
    p             = place("n2", "d", 1, 1); /* other node */
    p.task.ports  = &http;
    p.task.nports = 1;
    CHECK(claim_as("web", 1, 4, &p, 1).code == AT_CLAIM_ACCEPTED);
    status("n1", "a", AT_TASK_FAILED); /* frees the port */
    p.node    = "n1";
    p.task.id = "e";
    CHECK(claim_as("web", 1, 5, &p, 1).code == AT_CLAIM_ACCEPTED);
    at_port twice[] = {
        { 90, 1, AT_TCP },
        { 90, 2, AT_TCP }
    };
    p.task.id     = "f";
    p.task.ports  = twice;
    p.task.nports = 2;
    CHECK(claim_as("web", 1, 6, &p, 1).code == AT_CLAIM_NO_FIT);
}

static void test_conditions(void) {
    setup();
    CHECK(claim1(1, "n1", "a", 1, 1) == AT_CLAIM_ACCEPTED);
    at_condition    k = { AT_IF_GROUP_ABSENT, "n1", "g" };
    at_placement    p = place("n1", "b", 1, 1);
    at_claim        m = { 2, &p, &k, 1, 1 };
    at_claim_result r;
    at_cluster_claim(c, "web", 1, &m, &r);
    CHECK(r.code == AT_CLAIM_CONDITION);
    status("n1", "a", AT_TASK_EXITED); /* ended tasks don't count */
    at_cluster_claim(c, "web", 1, &m, &r);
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
    at_task_stop stop = {
        { "web", "a" },
        5
    };
    CHECK(at_cluster_task_stop(c, &stop)->stop == 1);
    status("n1", "a", AT_TASK_EXITED);
    CHECK(at_cluster_find_task(c, "web", "a")->exit_code == 3);
    CHECK(at_cluster_task_stop(c, &stop) == NULL);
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
        ""
    };
    up("n1", &s, 1);
    CHECK(state("a") == AT_TASK_LOST && at_cluster_node(c, "n1")->status == AT_NODE_UP);
    CHECK(at_cluster_node(c, "n1")->used_cpu == 0);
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
        ""
    };
    up("n1", &s, 1);
    CHECK(state("a") == AT_TASK_EXITED);  /* caught up */
    CHECK(state("b") == AT_TASK_LOST);    /* vanished */
    CHECK(state("d") == AT_TASK_CLAIMED); /* never got there; sent again */
}

int main(void) {
    test_resources();
    test_all_or_nothing();
    test_retry();
    test_fencing();
    test_ports();
    test_conditions();
    test_status();
    test_node_loss();
    test_report();
    at_cluster_free(c);
    puts("test_cluster ok");
    return 0;
}
