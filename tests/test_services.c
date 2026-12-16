#include "check.h"
#include "core/util.h"
#include "cli/progress.h"
#include "services/plan.h"

#include <string.h>

#define MB        (1ull << 20)
#define COUNT(a)  (sizeof(a) / sizeof *(a))
#define WEB(keys) "{\"services\": {\"web\": {\"image\": \"nginx\"" keys "}}}"

static at_view          view;
static at_services      services;
static at_service_state state;
static uint64_t         now;
static uint8_t          health; /* of copies that are added or changed now */

static int parse(at_services *out, const char *text) {
    char error[256] = "";
    int  ok         = at_services_parse(out, text, strlen(text), error, sizeof error);
    CHECK(ok == !*error);
    return ok;
}

static void use(const char *text) {
    at_services_free(&services);
    CHECK(parse(&services, text) && services.n == 1);
}

static void got(const at_node_info *info) {
    at_buf b = { 0 };
    CHECK(at_encode_node_info(&b, info) == AT_OK);
    at_frame f = { AT_MSG_NODE, 0, 0, b.data, b.len };
    CHECK(at_view_got_node(&view, &f));
    at_buf_free(&b);
}

static void node(const char *id, uint8_t status, uint64_t used_mb) {
    at_resources total = { 4000, 1024 * MB };
    at_resources used  = { 0, used_mb * MB };
    const char  *data  = "data";
    at_node_info info  = { 1, id, status, "linux", "amd64", total, used, &data, !strcmp(id, "n2"), NULL, 0, "" };
    got(&info);
}

/* Takes one port of a node, in place of any others; or with n = 0, none. */
static void taken(const char *id, at_taken_port port, uint32_t n) {
    at_node_info info = at_view_find_node(&view, id)->info;
    info.ports        = &port;
    info.nports       = n;
    got(&info);
}

/* Adds or changes a copy of the service; hash NULL means the current one. */
static at_view_task *copy(const char *hash, const char *name, const char *on, uint8_t task_state) {
    char id[AT_ID_MAX + 1];
    snprintf(id, sizeof id, "web.%s.%s", hash ? hash : services.items[0].hash, name);
    at_resources   r      = { 100, 64 * MB };
    at_task_ref    ref    = { "services", id };
    at_task_status status = { ref, task_state, 0, "", health };
    at_task_info   info   = { 1, status, "web", on, "nginx", r, 0, NULL, 0, 0, 0 };
    at_buf         b      = { 0 };
    CHECK(at_encode_task_info(&b, &info) == AT_OK);
    at_frame      f = { AT_MSG_TASK, 0, 0, b.data, b.len };
    at_view_task *t = at_view_got_task(&view, &f);
    CHECK(t);
    at_buf_free(&b);
    t->running_since = task_state == AT_TASK_RUNNING ? 1 : 0;
    return t;
}

static at_plan plan(void) {
    return at_plan_service(&view, "services", &services.items[0], now);
}

static int nothing_to_do(void) {
    return !plan().start && !plan().stop;
}

static int placed_on(const char *node_id) {
    const char *n = at_plan_node(&view, "services", &services.items[0], &state);
    return strcmp(n ? n : "", node_id) == 0;
}

static void reset(const char *text) {
    at_view_clear(&view);
    memset(&state, 0, sizeof state);
    now    = 1000000;
    health = AT_HEALTH_UNCHECKED;
    use(text);
    node("n1", AT_NODE_UP, 0);
    node("n2", AT_NODE_UP, 100);
}

static void test_parse(void) {
    use("\xef\xbb\xbf{ // comment\n\"services\": {\"web\": {\"image\": \"nginx\", \"count\": 3, \"cpu\": 0.5, \"memory\": \"1g\","
        "\"args\": [\"a\", \"b\"], \"env\": {\"A\": \"x=y\", \"B\": \"\"}, \"ports\": [\"80:81\", \"80:82/udp\"],}}}");
    const at_service *s = at_services_find(&services, "web");
    CHECK(s && s->count == 3 && strlen(s->hash) == AT_HASH_LEN && !at_services_find(&services, "we"));

    const at_task *t = &s->task;
    CHECK(!strcmp(t->group, "web") && !strcmp(t->image, "nginx") && t->resources.cpu_milli == 500 && t->resources.memory == 1024 * MB);
    CHECK(t->nargs == 2 && !strcmp(t->args[1], "b") && t->nenv == 2 && !strcmp(t->env[0], "A=x=y") && !strcmp(t->env[1], "B="));
    CHECK(t->nports == 2 && t->ports[0].host == 80 && t->ports[0].container == 81 && t->ports[1].protocol == AT_UDP);

    use(WEB(", \"ports\": [\"80:81/local\", \"53:53/udp/local\"], \"mounts\": [\"data:/a\", \"x.1:/b:ro\"], \"stop_timeout\": 3600"));
    t = &services.items[0].task;
    CHECK(t->ports[0].local && t->ports[0].protocol == AT_TCP && t->ports[1].local && t->ports[1].protocol == AT_UDP);
    CHECK(t->nmounts == 2 && !strcmp(t->mounts[0].volume, "data") && !strcmp(t->mounts[0].path, "/a") && !t->mounts[0].read_only);
    CHECK(!strcmp(t->mounts[1].volume, "x.1") && !strcmp(t->mounts[1].path, "/b") && t->mounts[1].read_only && t->stop_ms == 3600000);

    use(WEB(", \"health\": {\"every\": 5, \"command\": [\"/c\", \"x\"]}"));
    t = &services.items[0].task;
    CHECK(t->ncheck == 2 && !strcmp(t->check[1], "x") && t->check_ms == 5000 && t->grace_ms == 30000);
    use(WEB(", \"health\": \"a b\""));
    t = &services.items[0].task;
    CHECK(t->ncheck == 3 && !strcmp(t->check[0], "/bin/sh") && !strcmp(t->check[2], "a b") && t->check_ms == 10000);

    use(WEB(""));
    CHECK(services.items[0].count == 1 && services.items[0].task.resources.cpu_milli == 100);
    CHECK(!services.items[0].nnodes && at_services_allows(&services.items[0], "n9"));

    /* Its nodes, in order of name. */
    use(WEB(", \"nodes\": [\"n2\", \"n1\"]"));
    const at_service *pinned = &services.items[0];
    CHECK(pinned->nnodes == 2 && !strcmp(pinned->nodes[0], "n1") && !strcmp(pinned->nodes[1], "n2"));
    CHECK(at_services_allows(pinned, "n2") && !at_services_allows(pinned, "n3"));

    at_services none;
    CHECK(parse(&none, "{\"services\": {}}") && none.n == 0);
    at_services_free(&none);
}

static void test_invalid(void) {
    static const char *const files[] = {
        "",
        "{",
        "[]",
        "{}",
        "null",
        "{\"services\": 1}",
        "{\"services\": {}, \"x\": 1}",
        "{\"services\": {\"web\": null}}",
        "{\"services\": {\"web\": {\"cpu\": 1}}}",
        "{\"services\": {\"web\": {\"image\": 1}}}",
        "{\"services\": {\"web\": {\"image\": \"\"}}}",
        "{\"services\": {\"Web\": {\"image\": \"a\"}}}",
        "{\"services\": {\"web\": {\"image\": \"a\"}, \"web\": {\"image\": \"a\"}}}",
        "{\"services\": {\"a234567890123456789012345678901234567890123456\": {\"image\": \"a\"}}}",
        WEB(", \"image\": \"b\""),
        WEB(", \"x\": 1"),
        WEB(", \"count\": -1"),
        WEB(", \"count\": 1.5"),
        WEB(", \"count\": 1001"),
        WEB(", \"overlap\": 0"),
        WEB(", \"count\": 4294967297"),
        WEB(", \"count\": \"1\""),
        WEB(", \"cpu\": 0"),
        WEB(", \"cpu\": true"),
        WEB(", \"memory\": 64"),
        WEB(", \"memory\": \"1k\""),
        WEB(", \"args\": \"x\""),
        WEB(", \"args\": [1]"),
        WEB(", \"env\": [\"A=b\"]"),
        WEB(", \"env\": {\"A\": 1}"),
        WEB(", \"env\": {\"A=\": \"b\"}"),
        WEB(", \"env\": {\"A\": \"b\", \"A\": \"c\"}"),
        WEB(", \"ports\": [80]"),
        WEB(", \"ports\": [\"80\"]"),
        WEB(", \"ports\": [\"80:1\", \"80:2\"]"),
        WEB(", \"ports\": [\"80:80/sctp\"]"),
        WEB(", \"ports\": [\"-1:80\"]"),
        WEB(", \"ports\": [\"80:80x\"]"),
        WEB(", \"ports\": [\"80:80/\"]"),
        WEB(", \"ports\": [\"80:80:80\"]"),
        WEB(", \"ports\": [\"80:80/local/udp\"]"),
        WEB(", \"ports\": [\"80:80\", \"80:81/local\"]"),
        WEB(", \"mounts\": \"data:/a\""),
        WEB(", \"mounts\": [\"data\"]"),
        WEB(", \"mounts\": [\":/a\"]"),
        WEB(", \"mounts\": [\"/srv:/a\"]"),
        WEB(", \"mounts\": [\"data:a\"]"),
        WEB(", \"mounts\": [\"data:/\"]"),
        WEB(", \"mounts\": [\"data:/a:rw\"]"),
        WEB(", \"mounts\": [\"data:/a:\"]"),
        WEB(", \"mounts\": [\"data:/a\", \"other:/a\"]"),
        WEB(", \"stop_timeout\": 0"),
        WEB(", \"stop_timeout\": 3601"),
        WEB(", \"stop_timeout\": \"10\""),
        WEB(", \"node\": \"n1\""),
        WEB(", \"nodes\": \"n1\""),
        WEB(", \"nodes\": []"),
        WEB(", \"nodes\": [1]"),
        WEB(", \"nodes\": [\"\"]"),
        WEB(", \"nodes\": [\"N1\"]"),
        WEB(", \"nodes\": [\"n1\", \"n1\"]"),
        WEB(", \"nodes\": null"),
        WEB(", \"health\": \"\""),
        WEB(", \"health\": 1"),
        WEB(", \"health\": []"),
        WEB(", \"health\": [1]"),
        WEB(", \"health\": {}"),
        WEB(", \"health\": {\"every\": 5}"),
        WEB(", \"health\": {\"command\": \"a\", \"every\": 0}"),
        WEB(", \"health\": {\"command\": \"a\", \"grace\": 3601}"),
        WEB(", \"health\": {\"command\": \"a\", \"x\": 1}"),
        WEB(", \"health\": {\"command\": \"a\", \"command\": \"b\"}"),
    };
    at_services out;
    for (size_t i = 0; i < COUNT(files); i++) {
        CHECK(!parse(&out, files[i]));
    }

    /* Longer than a message may be. */
    char name[6001], text[8192];
    memset(name, 'a', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    snprintf(text, sizeof text, "{\"services\": {\"web\": {\"image\": \"%s\"}}}", name);
    CHECK(!parse(&out, text));
}

static void test_hash(void) {
    static const char *const different[] = {
        WEB(""),
        "{\"services\": {\"web\": {\"image\": \"b\"}}}",
        WEB(", \"cpu\": 2"),
        WEB(", \"memory\": \"1g\""),
        WEB(", \"args\": [\"x\"]"),
        WEB(", \"args\": [\"\", \"x\"]"),
        WEB(", \"env\": {\"x\": \"\"}"),
        WEB(", \"ports\": [\"1:1\"]"),
        WEB(", \"ports\": [\"1:1/udp\"]"),
        WEB(", \"ports\": [\"1:1/local\"]"),
        WEB(", \"mounts\": [\"data:/a\"]"),
        WEB(", \"mounts\": [\"data:/a:ro\"]"),
        WEB(", \"mounts\": [\"data:/b\"]"),
        WEB(", \"mounts\": [\"dat:/a\"]"),
        WEB(", \"stop_timeout\": 10"),
        WEB(", \"health\": \"a\""),
        WEB(", \"health\": [\"a\"]"),
        WEB(", \"health\": {\"command\": \"a\", \"every\": 9}"),
        WEB(", \"health\": {\"command\": \"a\", \"grace\": 9}"),
        WEB(", \"nodes\": [\"n1\"]"),
        WEB(", \"nodes\": [\"n1\", \"n2\"]"),
    };
    char hashes[COUNT(different)][AT_HASH_LEN + 1];
    for (size_t i = 0; i < COUNT(different); i++) {
        use(different[i]);
        memcpy(hashes[i], services.items[0].hash, sizeof hashes[i]);
        for (size_t k = 0; k < i; k++) {
            CHECK(strcmp(hashes[i], hashes[k]) != 0);
        }
    }

    /* Another count needs no new copies, nor the same nodes in another order. */
    use(WEB(", \"count\": 9, \"cpu\": 0.1"));
    CHECK(!strcmp(services.items[0].hash, hashes[0]));
    use(WEB(", \"nodes\": [\"n2\", \"n1\"]"));
    CHECK(!strcmp(services.items[0].hash, hashes[COUNT(different) - 1]));
}

static void test_count(void) {
    reset(WEB(", \"count\": 2"));
    CHECK(plan().start && !plan().stop);
    at_view_task *a = copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(plan().start);
    copy(NULL, "b", "n2", AT_TASK_CLAIMED);
    CHECK(nothing_to_do());

    /* A copy that is lost must be replaced; one that is stopping, or whose
     * node is merely disconnected, must not. */
    a->stopping = 1;
    CHECK(nothing_to_do());
    a->stopping = 0;
    node("n1", AT_NODE_DOWN, 0);
    CHECK(nothing_to_do());
    copy(NULL, "a", "n1", AT_TASK_LOST);
    CHECK(plan().start);

    /* Too many: the one that does not run goes first. */
    copy(NULL, "c", "n2", AT_TASK_RUNNING);
    const at_view_task *d = copy(NULL, "d", "n2", AT_TASK_STARTING);
    copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(plan().stop == d);
}

static void test_update(void) {
    reset(WEB(", \"count\": 2"));
    at_view_task       *a     = copy("00000000", "a", "n1", AT_TASK_RUNNING);
    const at_view_task *b     = copy("00000000", "b", "n2", AT_TASK_RUNNING);
    const at_view_task *first = plan().stop;
    CHECK(first == a || first == b);

    /* One at a time, each only after the last one settled. */
    a->stopping = 1;
    CHECK(nothing_to_do());
    copy("00000000", "a", "n1", AT_TASK_EXITED);
    CHECK(plan().start && !plan().stop);
    copy(NULL, "c", "n1", AT_TASK_STARTING);
    CHECK(nothing_to_do());
    at_view_task *c  = copy(NULL, "c", "n1", AT_TASK_RUNNING);
    c->running_since = now - AT_SETTLE_MS + 1;
    CHECK(nothing_to_do());
    now++;
    CHECK(plan().stop == b);

    /* Not while a node is away: its copies may not be running. */
    node("n1", AT_NODE_DOWN, 0);
    CHECK(nothing_to_do());
    node("n1", AT_NODE_UP, 0);

    /* An old copy that does not run yet can go at once. */
    b                = copy("00000000", "b", "n2", AT_TASK_STARTING);
    c->running_since = now;
    CHECK(plan().stop == b);
    copy("00000000", "b", "n2", AT_TASK_EXITED);
    copy(NULL, "e", "n2", AT_TASK_RUNNING);
    CHECK(nothing_to_do());

    /* A service whose name starts the same is another service. */
    use("{\"services\": {\"we\": {\"image\": \"nginx\"}}}");
    CHECK(plan().start && !plan().stop);
}

static void test_place(void) {
    reset(WEB(", \"count\": 3"));
    CHECK(placed_on("n1")); /* most free memory */
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(placed_on("n2")); /* spread */
    copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(placed_on("n1"));
    node("n1", AT_NODE_UP, 1000);
    CHECK(placed_on("n2")); /* n1 is full */

    char avoid[1][AT_ID_MAX + 1] = { "n2" };
    state.avoid                  = avoid;
    state.navoid                 = 1;
    CHECK(placed_on(""));
    node("n1", AT_NODE_UP, 0);
    CHECK(placed_on("n1"));
    node("n1", AT_NODE_DOWN, 0);
    CHECK(placed_on(""));

    /* With ports, one copy per node, also while that one is stopping. */
    reset(WEB(", \"count\": 3, \"ports\": [\"80:80\"]"));
    copy(NULL, "a", "n1", AT_TASK_RUNNING)->stopping = 1;
    CHECK(placed_on("n2"));
    copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(placed_on(""));
    copy(NULL, "a", "n1", AT_TASK_EXITED);
    CHECK(placed_on("n1"));

    /* Only where the volumes are. n2 has "data". */
    reset(WEB(", \"mounts\": [\"data:/a\", \"data:/b:ro\"]"));
    CHECK(placed_on("n2"));
    copy(NULL, "a", "n2", AT_TASK_RUNNING);
    CHECK(placed_on("n2"));
    node("n2", AT_NODE_DOWN, 0);
    CHECK(placed_on(""));
    reset(WEB(", \"mounts\": [\"data:/a\", \"other:/b\"]"));
    CHECK(placed_on(""));

    /* Only on its nodes, even when another has more room. */
    reset(WEB(", \"count\": 2, \"nodes\": [\"n2\"]"));
    CHECK(placed_on("n2"));
    copy(NULL, "a", "n2", AT_TASK_RUNNING);
    CHECK(placed_on("n2"));
    node("n2", AT_NODE_DOWN, 0);
    CHECK(placed_on(""));
}

static int status_is(int kind, uint32_t running, const char *text) {
    at_status st;
    at_status_of(&view, "services", &services.items[0], 1, &st);
    return st.kind == kind && st.running == running && strncmp(st.text, text, strlen(text)) == 0;
}

static void test_overlap(void) {
    reset(WEB(", \"count\": 2, \"overlap\": false"));
    CHECK(!services.items[0].overlap);
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(nothing_to_do());

    /* Lost with its node, a copy holds its place while the node may still run it. */
    node("n1", AT_NODE_LOST, 0);
    const at_view_task *a = copy(NULL, "a", "n1", AT_TASK_LOST);
    CHECK(at_plan_holds(&view, a, &services.items[0]) && nothing_to_do());
    CHECK(status_is(AT_STATUS_STUCK, 1, "waiting: node n1 is lost, and may still run a copy"));

    /* Not once the node is back, whose worker stops it, or removed. */
    node("n1", AT_NODE_UP, 0);
    CHECK(!at_plan_holds(&view, a, &services.items[0]) && plan().start);
    node("n1", AT_NODE_REMOVED, 0);
    CHECK(plan().start);

    /* Nor when copies may overlap, as by default. */
    node("n1", AT_NODE_LOST, 0);
    use(WEB(", \"count\": 2"));
    CHECK(services.items[0].overlap && !at_plan_holds(&view, a, &services.items[0]));
}

static void test_health(void) {
    reset(WEB(", \"count\": 2"));
    at_view_task *a = copy(NULL, "a", "n1", AT_TASK_RUNNING);
    at_view_task *b = copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(!plan().sick);

    /* If both fail: one at a time, and not while its node is away. */
    a->info.status.health = AT_HEALTH_BAD;
    CHECK(plan().sick == a && nothing_to_do());
    b->info.status.health = AT_HEALTH_BAD;
    CHECK(plan().sick);
    a->stopping = 1;
    CHECK(!plan().sick && nothing_to_do());
    a->stopping           = 0;
    b->info.status.health = AT_HEALTH_GOOD;
    node("n1", AT_NODE_DOWN, 0);
    CHECK(!plan().sick);

    /* An update waits for the new copy to be healthy. */
    reset(WEB(", \"count\": 2"));
    b                     = copy("00000000", "b", "n2", AT_TASK_RUNNING);
    a                     = copy(NULL, "a", "n1", AT_TASK_RUNNING);
    a->info.status.health = AT_HEALTH_UNKNOWN;
    CHECK(nothing_to_do() && !plan().sick);
    a->info.status.health = AT_HEALTH_BAD;
    CHECK(nothing_to_do() && plan().sick == a);
    a->info.status.health = AT_HEALTH_GOOD;
    CHECK(plan().stop == b);

    /* An old copy that fails can go at once. */
    a->info.status.health = AT_HEALTH_UNKNOWN;
    b->info.status.health = AT_HEALTH_BAD;
    CHECK(plan().stop == b && !plan().sick);
}

static void test_health_backoff(void) {
    reset(WEB(""));
    at_view_task *t       = copy(NULL, "a", "n1", AT_TASK_RUNNING);
    t->info.status.health = AT_HEALTH_BAD;
    t->running_since      = now - AT_SETTLE_MS;
    at_plan_ended(&state, t, now);
    at_plan_ended(&state, t, now);
    CHECK(state.failures == 2);
    t->running_since = now - AT_LONG_MS; /* it worked for a long time */
    at_plan_ended(&state, t, now);
    CHECK(state.failures == 0);
}

static void test_health_status(void) {
    reset(WEB(""));
    health = AT_HEALTH_UNKNOWN;
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_BUSY, 0, "starting: waiting for its health check"));
    health = AT_HEALTH_BAD;
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_STUCK, 0, "failing: the last copy failed its health check"));

    /* The same while it is replaced. */
    copy(NULL, "a", "n1", AT_TASK_EXITED)->stopping = 1;
    health                                          = AT_HEALTH_UNKNOWN;
    copy(NULL, "b", "n1", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_STUCK, 0, "failing"));
    health = AT_HEALTH_GOOD;
    copy(NULL, "b", "n1", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_WELL, 1, "running"));
}

static void test_backoff(void) {
    static const uint64_t delays[] = { 1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000 };
    reset(WEB(""));
    at_view_task *t = copy(NULL, "a", "n1", AT_TASK_FAILED);
    for (size_t i = 0; i < COUNT(delays); i++) {
        at_plan_ended(&state, t, now);
        CHECK(state.next_start == now + delays[i]);
    }
    for (int i = 0; i < 100; i++) {
        at_plan_ended(&state, t, now);
    }
    CHECK(state.next_start == now + 60000);

    /* One that ran well starts over; a lost one changes nothing. */
    t                = copy(NULL, "a", "n1", AT_TASK_EXITED);
    t->running_since = now - AT_SETTLE_MS;
    at_plan_ended(&state, t, now);
    CHECK(state.failures == 0 && state.next_start == now + 1000);
    at_plan_ended(&state, copy(NULL, "a", "n1", AT_TASK_LOST), now + 5);
    CHECK(state.failures == 0 && state.next_start == now + 1000);
}

static void test_status(void) {
    reset(WEB(", \"count\": 2"));
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: the supervisor"));
    copy(NULL, "a", "n1", AT_TASK_STARTING);
    CHECK(status_is(AT_STATUS_BUSY, 0, "starting"));
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    at_view_task *b = copy(NULL, "b", "n2", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_WELL, 2, "running"));
    node("n2", AT_NODE_DOWN, 0);
    CHECK(status_is(AT_STATUS_BUSY, 2, "node n2"));
    node("n2", AT_NODE_UNVERIFIED, 0);
    CHECK(status_is(AT_STATUS_STUCK, 2, "node n2 is unverified: atlas nodes trust n2"));
    node("n2", AT_NODE_UP, 0);

    /* One fails, and is not made good by the next that merely starts. */
    copy(NULL, "b", "n2", AT_TASK_EXITED);
    CHECK(status_is(AT_STATUS_STUCK, 1, "failing: the last copy ended with exit code 0"));
    copy(NULL, "c", "n2", AT_TASK_STARTING);
    CHECK(status_is(AT_STATUS_STUCK, 1, "failing"));
    b->ended_before = 1;
    CHECK(status_is(AT_STATUS_BUSY, 1, "starting"));
    copy(NULL, "c", "n2", AT_TASK_RUNNING);
    CHECK(status_is(AT_STATUS_WELL, 2, "running"));

    /* Others on their way out. */
    copy("00000000", "d", "n1", AT_TASK_RUNNING)->stopping = 1;
    CHECK(status_is(AT_STATUS_BUSY, 2, "updating"));
    copy("00000000", "d", "n1", AT_TASK_EXITED);
    CHECK(!at_status_leftovers(&view, "services", &services));
    use("{\"services\": {\"we\": {\"image\": \"nginx\"}}}");
    CHECK(at_status_leftovers(&view, "services", &services) && !at_status_leftovers(&view, "other", &services));

    /* A bad update leaves old copies. */
    reset(WEB(", \"count\": 2"));
    copy("00000000", "a", "n1", AT_TASK_RUNNING);
    copy(NULL, "b", "n2", AT_TASK_EXITED);
    CHECK(status_is(AT_STATUS_STUCK, 0, "failing: the last copy ended with exit code 0; see atlas logs (still running the old version: 1)"));

    /* Why there is no place. */
    reset(WEB(", \"mounts\": [\"none:/a\"]"));
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: no connected node has the volume none"));
    reset(WEB(", \"ports\": [\"80:1\"]"));
    at_taken_port http = { 80, AT_TCP }, udp = { 80, AT_UDP };
    CHECK(placed_on("n1"));
    taken("n1", http, 1);
    CHECK(placed_on("n2"));
    taken("n2", udp, 1);
    CHECK(placed_on("n2"));
    taken("n2", http, 1);
    CHECK(placed_on("") && status_is(AT_STATUS_STUCK, 0, "waiting: its ports are taken on every node that has room"));
    taken("n1", http, 0);
    CHECK(placed_on("n1"));
    reset(WEB(", \"memory\": \"2g\""));
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: no node has room for 0.10 CPU and 2048 MiB"));
    node("n1", AT_NODE_DOWN, 0);
    node("n2", AT_NODE_LOST, 0);
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: no node is connected"));
}

/**
 * Checks why a copy of a service that lists its nodes waits: the reason is
 * about those nodes, and names them.
 */
static void test_status_pinned(void) {
    reset(WEB(", \"nodes\": [\"n2\", \"n3\"]"));
    node("n2", AT_NODE_DOWN, 0);
    CHECK(placed_on("") && status_is(AT_STATUS_STUCK, 0, "waiting: none of its nodes is connected (n2, n3)"));
    reset(WEB(", \"nodes\": [\"n1\"], \"mounts\": [\"data:/a\"]"));
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: none of its nodes has the volume data (n1)"));
    reset(WEB(", \"nodes\": [\"n2\"], \"memory\": \"1000m\""));
    CHECK(status_is(AT_STATUS_STUCK, 0, "waiting: none of its nodes has room for 0.10 CPU and 1000 MiB (n2)"));

    /* n1 has a free port, but the service may not run there. */
    reset(WEB(", \"nodes\": [\"n2\"], \"ports\": [\"80:1\"]"));
    at_taken_port http = { 80, AT_TCP };
    taken("n2", http, 1);
    CHECK(placed_on("") && status_is(AT_STATUS_STUCK, 0, "waiting: its ports are taken on each of its nodes that has room (n2)"));
}

static void test_progress(void) {
    at_progress p = { 0 };
    reset(WEB(""));
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 1000) == AT_PROGRESS_DONE); /* nothing to do */
    at_progress_free(&p, &services);

    reset(WEB(""));
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 1000) == AT_PROGRESS_GOING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 11000) == AT_PROGRESS_STUCK);
    copy(NULL, "a", "n1", AT_TASK_STARTING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 99000) == AT_PROGRESS_GOING); /* a slow pull */
    copy(NULL, "a", "n1", AT_TASK_RUNNING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 100000) == AT_PROGRESS_GOING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 104999) == AT_PROGRESS_GOING);
    CHECK(at_progress_step(&p, &view, "services", &services, 1, 105000) == AT_PROGRESS_DONE);
    at_progress_free(&p, &services);
}

/* What a warning function wrote, and how many warnings it counted. */
static char   warned[1024];
static size_t nwarned;

static int warns(const char *text) {
    return strstr(warned, text) != NULL;
}

/* Reads what one of them wrote. */
static void read_warned(FILE *f) {
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    warned[fread(warned, 1, sizeof warned - 1, f)] = 0;
    fclose(f);
}

static void warn_copies(const char *file) {
    FILE *f = tmpfile();
    CHECK(f);
    use(file);
    nwarned = at_progress_warn_copies(f, &services);
    read_warned(f);
}

static void warn_nodes(const char *file) {
    FILE *f = tmpfile();
    CHECK(f);
    reset(file);
    nwarned = at_progress_warn_nodes(f, &view, &services);
    read_warned(f);
}

static void test_warnings(void) {
    /* Copies with ports that cannot all have a node of their own. */
    warn_copies(WEB(", \"count\": 3, \"ports\": [\"80:80\"], \"nodes\": [\"n1\", \"n2\"]"));
    CHECK(nwarned == 1 && warns("warning: web has ports, 3 copies and 2 nodes, so 1 of its copies can never run"));
    warn_copies(WEB(", \"count\": 2, \"ports\": [\"80:80\"], \"nodes\": [\"n1\", \"n2\"]"));
    CHECK(nwarned == 0 && !*warned);
    warn_copies(WEB(", \"count\": 3, \"nodes\": [\"n1\"]")); /* no ports: they can share it */
    CHECK(nwarned == 0);
    warn_copies(WEB(", \"count\": 3, \"ports\": [\"80:80\"]")); /* any node: the cluster may grow */
    CHECK(nwarned == 0);

    /* Nodes that the cluster does not know. */
    warn_nodes(WEB(", \"nodes\": [\"n1\", \"n7\", \"n9\"]"));
    CHECK(nwarned == 2 && warns("warning: web lists the node n7, which the cluster does not know; it may be added later") && warns("node n9"));
    warn_nodes(WEB(", \"nodes\": [\"n2\"]"));
    CHECK(nwarned == 0);
    node("n2", AT_NODE_LOST, 0); /* lost, but known */
    CHECK(at_progress_warn_nodes(stdout, &view, &services) == 0);
}

int main(void) {
    test_parse();
    test_invalid();
    test_hash();
    test_count();
    test_overlap();
    test_update();
    test_place();
    test_backoff();
    test_health();
    test_health_backoff();
    test_health_status();
    test_status();
    test_status_pinned();
    test_progress();
    test_warnings();
    at_view_clear(&view);
    at_services_free(&services);
    puts("test_services ok");
    return 0;
}
