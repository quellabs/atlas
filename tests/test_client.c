#include "check.h"
#include "core/util.h"
#include "manager/client/identity.h"
#include "manager/client/masters.h"
#include "manager/client/inbound.h"
#include "manager/client/outbound.h"
#include "manager/client/upstream.h"
#include "manager/lines.h"
#include "web/http.h"

#include <stdio.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define A 0xaaaaaaaaaaaaaaaaull
#define B 0xbbbbbbbbbbbbbbbbull
#define C 0xccccccccccccccccull

static char why[256];

/**
 * Checks whether a master may lead a manager.
 * @param have        what the manager accepted last
 * @param instance    what the master leads
 * @param generation  its generation
 * @param history     where it came from
 * @param n           how many
 * @return            nonzero if it may
 */
static int may(at_identity have, uint64_t instance, uint64_t generation, const uint64_t *history, size_t n) {
    why[0] = '\0';
    int ok = at_identity_check(&have, instance, generation, history, n, why, sizeof why);
    CHECK(ok == !why[0]);
    return ok;
}

/**
 * Checks the rules for which instance of the cluster a manager goes with.
 */
static void test_identity(void) {
    const uint64_t only_a[] = { A }, a_b[] = { A, B }, a_b_c[] = { A, B, C }, c_b[] = { C, B };
    at_identity    none = { .instance = 0, .generation = 0 }, at_a = { .instance = A, .generation = 0 }, at_b = { .instance = B, .generation = 1 };

    /* A history must be whole, and end with the instance itself. */
    CHECK(may(none, A, 0, only_a, 1));
    CHECK(!may(none, A, 1, only_a, 1));
    CHECK(!may(none, B, 0, only_a, 1));
    CHECK(!may(none, A, 0, only_a, 0));
    CHECK(!may(none, 0, 0, (const uint64_t[]){ 0 }, 1));

    /* The same instance, as long as it does not go back. */
    CHECK(may(at_a, A, 0, only_a, 1));
    CHECK(may(at_b, B, 1, a_b, 2));
    CHECK(!may((at_identity){ .instance = B, .generation = 2 }, B, 1, a_b, 2));

    /* Another instance only if it follows ours, at our generation. */
    CHECK(may(at_a, B, 1, a_b, 2));
    CHECK(may(at_a, C, 2, a_b_c, 3));
    CHECK(may(at_b, C, 2, a_b_c, 3));
    CHECK(!may(at_a, B, 1, c_b, 2));
    CHECK(!may(at_b, A, 0, only_a, 1));
    CHECK(!may((at_identity){ .instance = C, .generation = 1 }, B, 1, a_b, 2));
    CHECK(!may((at_identity){ .instance = C, .generation = 0 }, C, 0, only_a, 1));
}

/**
 * Checks that what a manager accepted is kept, and that a broken file is not
 * taken for nothing.
 */
static void test_identity_file(void) {
    const char *path = "identity.json";
    at_identity in   = { .instance = B, .generation = 7 }, out;
    remove(path);
    CHECK(at_identity_load(&out, path, why, sizeof why) && out.instance == 0);
    CHECK(at_identity_load(&out, NULL, why, sizeof why) && out.instance == 0);
    CHECK(at_identity_save(&in, NULL));

    CHECK(at_identity_save(&in, path));
    CHECK(at_identity_load(&out, path, why, sizeof why));
    CHECK(out.instance == B && out.generation == 7 && out.nmasters == 0);

    /* The masters are kept with it. */
    in.nmasters = 2;
    strcpy(in.masters[0], "10.0.0.1:7401");
    strcpy(in.masters[1], "10.0.0.2:7401");
    CHECK(at_identity_save(&in, path));
    CHECK(at_identity_load(&out, path, why, sizeof why));
    CHECK(out.instance == B && out.nmasters == 2 && strcmp(out.masters[1], "10.0.0.2:7401") == 0);

    CHECK(at_replace_file(path, "{\"masters\": [\"\"]}", 17, 0600));
    CHECK(!at_identity_load(&out, path, why, sizeof why));

    CHECK(at_replace_file(path, "{\"instance\": \"xyz\"}", 19, 0600));
    CHECK(!at_identity_load(&out, path, why, sizeof why) && strstr(why, "remove it"));
    remove(path);
}

/**
 * Checks the order in which a manager tries the masters: the leader it was
 * with, the address it was given, then the others, each once a round.
 */
static void test_masters_order(void) {
    at_identity known   = { 0 };
    const char *order[] = { "10.0.0.3:7401", "10.0.0.1:7401", "10.0.0.2:7401" };
    CHECK(strcmp(at_masters_pick(&known, "10.0.0.1:7401", "", 0), "10.0.0.1:7401") == 0);
    CHECK(strcmp(at_masters_pick(&known, "10.0.0.1:7401", "", 5), "10.0.0.1:7401") == 0);

    known.nmasters = 3;
    strcpy(known.masters[0], "10.0.0.1:7401");
    strcpy(known.masters[1], "10.0.0.2:7401");
    strcpy(known.masters[2], "10.0.0.3:7401");
    for (size_t turn = 0; turn < 6; turn++) {
        CHECK(strcmp(at_masters_pick(&known, "10.0.0.1:7401", "10.0.0.3:7401", turn), order[turn % 3]) == 0);
    }

    /* Without a leader, the address it was given comes first. */
    CHECK(strcmp(at_masters_pick(&known, "10.0.0.2:7401", "", 0), "10.0.0.2:7401") == 0);
    CHECK(strcmp(at_masters_pick(&known, "10.0.0.2:7401", "", 1), "10.0.0.1:7401") == 0);
}

/**
 * Turns an event into a message.
 * @param line  the event, as the master writes it
 * @param type  set to the message type
 * @param msg   set to the message
 * @return      nonzero if it is one
 */
static int inbound(const at_buf *line, uint16_t *type, at_buf *msg) {
    yyjson_doc *doc = yyjson_read((const char *)line->data, line->len, 0);
    msg->len        = 0;
    int ok          = doc && at_inbound_event(yyjson_doc_get_root(doc), "services", type, msg);
    yyjson_doc_free(doc);
    return ok;
}

/**
 * Checks that a node comes through as the master knows it.
 */
static void test_inbound_node(void) {
    const char   *volumes[]    = { "data" };
    const char   *attributes[] = { "rack=a", "disk=ssd" };
    at_taken_port ports[]      = {
        { 80, AT_TCP },
        { 53, AT_UDP }
    };
    at_node_info n = {
        1, "n1", AT_NODE_UP, "linux", "amd64", { 4000, 1u << 30 },
             { 1500, 1u << 20 },
             volumes, 1, ports, 2, "10.0.0.5", attributes, 2
    };
    at_buf       line = { 0 }, msg = { 0 };
    at_arena     arena = { 0 };
    at_node_info m;
    uint16_t     type;
    at_line_node(&line, &n);

    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_NODE);
    CHECK(at_decode_node_info(&arena, msg.data, msg.len, &m) == AT_OK);
    CHECK(strcmp(m.id, "n1") == 0 && m.status == AT_NODE_UP && strcmp(m.address, "10.0.0.5") == 0);
    CHECK(m.total.cpu_milli == 4000 && m.used.cpu_milli == 1500 && m.used.memory == 1u << 20);
    CHECK(m.nvolumes == 1 && strcmp(m.volumes[0], "data") == 0);
    CHECK(m.nports == 2 && m.ports[0].port == 80 && m.ports[1].port == 53 && m.ports[1].protocol == AT_UDP);
    CHECK(m.nattributes == 2 && strcmp(m.attributes[0], "rack=a") == 0 && strcmp(m.attributes[1], "disk=ssd") == 0);

    at_arena_free(&arena);
    at_buf_free(&line);
    at_buf_free(&msg);
}

/**
 * Checks that a task comes through as the master knows it.
 */
static void test_inbound_task(void) {
    at_port ports[] = {
        { 8080, 80, AT_TCP, 1 }
    };
    at_task_info t    = { 0 };
    at_buf       line = { 0 }, msg = { 0 };
    at_arena     arena = { 0 };
    at_task_info m;
    uint16_t     type;
    t.status = (at_task_status){
        { "services", "web.1" },
        AT_TASK_EXITED,
        3,
        "it ended",
        AT_HEALTH_BAD
    };
    t.group      = "web";
    t.node       = "n1";
    t.image      = "nginx";
    t.resources  = (at_resources){ 250, 1u << 26 };
    t.ports      = ports;
    t.nports     = 1;
    t.taken_over = 1;
    at_line_task(&line, &t);

    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_TASK);
    CHECK(at_decode_task_info(&arena, msg.data, msg.len, &m) == AT_OK);
    CHECK(strcmp(m.status.task.id, "web.1") == 0 && strcmp(m.status.task.owner, "services") == 0);
    CHECK(m.status.state == AT_TASK_EXITED && m.status.exit_code == 3 && m.status.health == AT_HEALTH_BAD);
    CHECK(strcmp(m.group, "web") == 0 && strcmp(m.node, "n1") == 0 && m.resources.cpu_milli == 250);
    CHECK(m.taken_over && !m.doubtful && !m.stopping);
    CHECK(m.nports == 1 && m.ports[0].host == 8080 && m.ports[0].container == 80 && m.ports[0].local);

    at_arena_free(&arena);
    at_buf_free(&line);
    at_buf_free(&msg);
}

/**
 * Checks the answers, the recovery and the end of what is told.
 */
static void test_inbound_others(void) {
    at_buf            line = { 0 }, msg = { 0 };
    at_arena          arena = { 0 };
    at_claim_result   r;
    at_recovery_state rec, in = { 2, 1 };
    uint16_t          type;
    at_line_claim(&line, "12345", "port_taken", NULL, "port 80 is taken");
    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_CLAIM_RESULT);
    CHECK(at_decode_claim_result(&arena, msg.data, msg.len, &r) == AT_OK);
    CHECK(r.seq == 12345 && r.code == AT_CLAIM_PORT_TAKEN && strcmp(r.message, "port 80 is taken") == 0);

    line.len = 0;
    at_line_claim(&line, "7", NULL, NULL, "");
    CHECK(inbound(&line, &type, &msg) && at_decode_claim_result(&arena, msg.data, msg.len, &r) == AT_OK);
    CHECK(r.seq == 7 && r.code == AT_CLAIM_ACCEPTED);

    line.len = 0;
    at_line_recovery(&line, &in);
    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_RECOVERY);
    CHECK(at_decode_recovery_state(&arena, msg.data, msg.len, &rec) == AT_OK && rec.generation == 2 && rec.recovering);

    at_manager_status manager, connected = { "batch", AT_MANAGER_CONNECTED };
    line.len = 0;
    at_line_manager(&line, &connected);
    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_MANAGER_STATUS);
    CHECK(at_decode_manager_status(&arena, msg.data, msg.len, &manager) == AT_OK && strcmp(manager.id, "batch") == 0 && manager.status == AT_MANAGER_CONNECTED);

    line.len = 0;
    at_line_ready(&line);
    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_SYNCED);
    line.len = 0;
    at_line_heartbeat(&line);
    CHECK(!inbound(&line, &type, &msg));

    /* The document is named after the manager, which the events leave out. */
    at_document text;
    line.len = 0;
    at_line_text(&line, "document", "{}", 2);
    CHECK(inbound(&line, &type, &msg) && type == AT_MSG_DOCUMENT);
    CHECK(at_decode_document(&arena, msg.data, msg.len, &text) == AT_OK && strcmp(text.name, "services") == 0 && text.len == 2);

    at_arena_free(&arena);
    at_buf_free(&line);
    at_buf_free(&msg);
}

/**
 * Checks that a claim that the supervisor makes reaches the master whole.
 */
static void test_outbound_claim(void) {
    const char *args[] = { "-g", "daemon off;" }, *env[] = { "A=1" }, *check[] = { "true" };
    at_port     ports[] = {
        { 8080, 80, AT_UDP, 0 }
    };
    at_mount mounts[] = {
        { "data", "/srv", 1 }
    };
    at_placement p = {
        "n1", { "web.1", "web", "nginx", { 500, 1u << 27 }, args, env, ports, mounts, 2, 1, 1, 1, 9000, check, 1, 2000, 4000 }
    };
    at_condition k     = { AT_IF_GROUP_ABSENT, "n1", "web" };
    at_claim     claim = { 99, &p, &k, 1, 1 };
    at_buf       msg = { 0 }, call = { 0 };
    at_ask       a;
    CHECK(at_encode_claim(&msg, &claim) == AT_OK);
    CHECK(at_outbound_call(AT_MSG_CLAIM, &msg, &call) == AT_OUTBOUND_CALL);
    CHECK(at_ask_parse(&a, (const char *)call.data, call.len) && a.kind == AT_ASK_CLAIM && strcmp(a.id, "99") == 0);

    const at_task *t = &a.claim.placements[0].task;
    CHECK(a.claim.nplacements == 1 && strcmp(a.claim.placements[0].node, "n1") == 0);
    CHECK(strcmp(t->id, "web.1") == 0 && strcmp(t->group, "web") == 0 && strcmp(t->image, "nginx") == 0);
    CHECK(t->resources.cpu_milli == 500 && t->resources.memory == 1u << 27 && t->stop_ms == 9000);
    CHECK(t->nargs == 2 && strcmp(t->args[1], "daemon off;") == 0 && t->nenv == 1 && strcmp(t->env[0], "A=1") == 0);
    CHECK(t->nports == 1 && t->ports[0].host == 8080 && t->ports[0].protocol == AT_UDP && !t->ports[0].local);
    CHECK(t->nmounts == 1 && strcmp(t->mounts[0].volume, "data") == 0 && t->mounts[0].read_only);
    CHECK(t->ncheck == 1 && t->check_ms == 2000 && t->grace_ms == 4000);
    CHECK(a.claim.nconditions == 1 && strcmp(a.claim.conditions[0].group, "web") == 0);

    at_ask_free(&a);
    at_buf_free(&msg);
    at_buf_free(&call);
}

/**
 * Checks the other calls.
 */
static void test_outbound_others(void) {
    at_task_ref    ref = { "services", "web.1" };
    at_log_request log = {
        { "services", "web.1" },
        50
    };
    at_document d   = { "services", (const uint8_t *)"{}", 2 };
    at_buf      msg = { 0 }, call = { 0 };
    CHECK(at_encode_task_ref(&msg, &ref) == AT_OK && at_outbound_call(AT_MSG_TASK_STOP, &msg, &call) == AT_OUTBOUND_CALL);
    CHECK(call.len == 16 && memcmp(call.data, "{\"stop\":\"web.1\"}", 16) == 0);

    msg.len = call.len = 0;
    CHECK(at_encode_log_request(&msg, &log) == AT_OK && at_outbound_call(AT_MSG_LOGS, &msg, &call) == AT_OUTBOUND_CALL);
    CHECK(strstr((const char *)call.data, "\"lines\":50") != NULL);

    msg.len = call.len = 0;
    CHECK(at_encode_document(&msg, &d) == AT_OK && at_outbound_call(AT_MSG_DOCUMENT_SET, &msg, &call) == AT_OUTBOUND_CALL);
    CHECK(at_outbound_call(AT_MSG_WATCH, &msg, &call) == AT_OUTBOUND_NONE);
    CHECK(at_outbound_call(AT_MSG_HELLO, &msg, &call) == AT_OUTBOUND_INVALID);

    at_buf_free(&msg);
    at_buf_free(&call);
}

/* ---- a manager that is replaced ---- */

#define API "127.0.0.1:17430"

/* What the master answers to each subscription, in turn. */
enum {
    LOSE,   /* lets it in, and loses the connection */
    FENCE,  /* lets it in, and then another instance takes over */
    FENCED, /* refuses it, as another instance has taken over */
    BUSY    /* refuses it, as another instance is connected */
};

static struct {
    const int *answers;
    int        n, asked, with_epoch[4]; /* of each: whether it showed an epoch */
    int        ready, fatal, waiting;
    at_net    *net;
} run;

/**
 * Lets a manager in, and ends its stream.
 * @param q       the subscription
 * @param fenced  whether the last event says that another has taken over
 */
static void let_in(at_http_request *q, int fenced) {
    const uint64_t       history[] = { A };
    at_line_subscription s         = { "s1", "web", 7, "atlas", A, 0, history, 1 };
    at_buf               b         = { 0 };
    at_line_subscribed(&b, &s);
    if (fenced) {
        at_line_error(&b, "fenced", "a newer instance has taken over", NULL);
    }

    at_http_stream(q, "application/x-ndjson");
    at_http_send(q, b.data, b.len);
    at_http_end(q);
    at_buf_free(&b);
}

/**
 * Answers a manager as the master would.
 * @param q  the request
 */
static void on_request(at_http_request *q) {
    if (strcmp(q->method, "POST") != 0 || run.asked == run.n) {
        at_http_answer(q, 404, "application/json", "", "{}", 2);
        return;
    }

    int answer                  = run.answers[run.asked];
    run.with_epoch[run.asked++] = strstr(q->body, "\"epoch\":7") != NULL;
    if (answer == LOSE || answer == FENCE) {
        let_in(q, answer == FENCE);
        return;
    }

    at_buf b = { 0 };
    at_line_error(&b, answer == BUSY ? "busy" : "fenced", "another instance", NULL);
    at_http_answer(q, 409, "application/json", "", b.data, b.len);
    at_buf_free(&b);
}

/**
 * Called when a request is gone.
 * @param q  not used
 */
static void on_request_gone(at_http_request *q) {
    (void)q;
}

/**
 * Counts how often the manager was let in.
 * @param u    not used
 * @param ctx  not used
 */
static void on_ready(at_upstream *u, void *ctx) {
    (void)u;
    (void)ctx;
    run.ready++;
}

/**
 * Called with an event, which this master does not send.
 * @param u    not used
 * @param f    not used
 * @param ctx  not used
 */
static void on_message(at_upstream *u, const at_frame *f, void *ctx) {
    (void)u;
    (void)f;
    (void)ctx;
}

/**
 * Called when the stream has ended.
 * @param u       not used
 * @param reason  not used
 * @param ctx     not used
 */
static void on_down(at_upstream *u, const char *reason, void *ctx) {
    (void)u;
    (void)reason;
    (void)ctx;
}

/**
 * Counts how often the manager was told to stop.
 * @param u       not used
 * @param reason  not used
 * @param ctx     not used
 */
static void on_fatal(at_upstream *u, const char *reason, void *ctx) {
    (void)u;
    (void)reason;
    (void)ctx;
    run.fatal++;
}

/**
 * Ends a run.
 * @param t  the timer
 */
static void on_end(uv_timer_t *t) {
    run.waiting = at_upstream_waiting(t->data);
    at_net_stop(run.net);
}

/**
 * Runs a manager against a master.
 * @param standby  whether it stands by
 * @param answers  what the master answers, in turn
 * @param n        how many
 * @param ms       how long
 */
static void run_manager(int standby, const int *answers, int n, uint64_t ms) {
    static const at_http_handlers     web      = { on_request, on_request_gone, 0 };
    static const at_upstream_handlers handlers = { on_ready, on_message, on_down, on_fatal };
    at_upstream_options               o        = { API, "web", standby, NULL };
    uv_timer_t                        end;
    memset(&run, 0, sizeof run);
    run.answers = answers;
    run.n       = n;
    run.net     = at_net_create(NULL);

    at_http     *server = at_http_start(at_net_loop(run.net), API, NULL, &web);
    at_upstream *u      = at_upstream_start(run.net, &o, &handlers, NULL, why, sizeof why);
    CHECK(server && u);
    uv_timer_init(at_net_loop(run.net), &end);
    end.data = u;
    uv_timer_start(&end, on_end, ms, 0);
    at_net_run(run.net);

    uv_close((uv_handle_t *)&end, NULL);
    at_upstream_stop(u);
    at_http_stop(server);
    at_net_destroy(run.net);
}

/**
 * Checks that a manager that stands by goes on standing by, as a new
 * instance, once another one has replaced it; and that any other stops.
 */
static void test_replaced(void) {
    const int refused[] = { LOSE, FENCED, BUSY }, ended[] = { FENCE, BUSY };
    run_manager(1, refused, 3, 5000); /* it tries again after 1 and 2 s */
    CHECK(run.fatal == 0 && run.ready == 1 && run.asked == 3 && run.waiting);
    CHECK(!run.with_epoch[0] && run.with_epoch[1] && !run.with_epoch[2]);

    run_manager(1, ended, 2, 2000);
    CHECK(run.fatal == 0 && run.ready == 1 && run.asked == 2 && run.waiting && !run.with_epoch[1]);

    run_manager(0, refused, 3, 2500);
    CHECK(run.fatal == 1 && run.asked == 2);
    run_manager(0, ended, 2, 2000);
    CHECK(run.fatal == 1 && run.asked == 1);
}

/**
 * Runs the tests.
 * @return  0
 */
int main(void) {
    test_identity();
    test_identity_file();
    test_masters_order();
    test_inbound_node();
    test_inbound_task();
    test_inbound_others();
    test_outbound_claim();
    test_outbound_others();
    test_replaced();
    puts("test_client ok");
    return 0;
}
