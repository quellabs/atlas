#include "atlas/state.h"
#include "check.h"

#include <string.h>

/* Encodes, decodes and encodes again: both encodings must match. Then every
 * truncation, and one extra byte, must be refused. Leaves the decoded message
 * in `out`, owned by `arena`. */
#define ROUND_TRIP(name, in, out)                                                       \
    do {                                                                                \
        at_buf b_ = { 0 }, again_ = { 0 };                                              \
        CHECK(at_encode_##name(&b_, (in)) == AT_OK);                                    \
        CHECK(at_decode_##name(&arena, b_.data, b_.len, (out)) == AT_OK);               \
        CHECK(at_encode_##name(&again_, (out)) == AT_OK);                               \
        CHECK(b_.len == again_.len && memcmp(b_.data, again_.data, b_.len) == 0);       \
        for (size_t n_ = 0; n_ <= b_.len + 1; n_++) {                                   \
            uint8_t  *exact_ = calloc(1, n_ + 1);                                       \
            at_arena  a_     = { 0 };                                                   \
            at_##name m_;                                                               \
            CHECK(exact_);                                                              \
            memcpy(exact_, b_.data, n_ < b_.len ? n_ : b_.len);                         \
            CHECK((at_decode_##name(&a_, exact_, n_, &m_) == AT_OK) == (n_ == b_.len)); \
            at_arena_free(&a_);                                                         \
            free(exact_);                                                               \
        }                                                                               \
        at_buf_free(&b_);                                                               \
        at_buf_free(&again_);                                                           \
    } while (0)

static at_arena arena;

static at_task sample_task(void) {
    static const char *args[]  = { "nginx", "-g", "daemon off;", "" };
    static const char *check[] = { "/check", "x" };
    static const char *env[]   = { "A=1", "EMPTY=" };
    static at_port     ports[] = {
        { 8080, 80, AT_TCP, 1 },
        { 5353, 53, AT_UDP, 0 }
    };
    static at_mount mounts[] = {
        { "data",   "/data",    0 },
        { "config", "/etc/app", 1 }
    };
    at_resources resources = { 1500, 1ull << 33 };
    at_task      t         = { "web-1", "web", "nginx:1.29", resources, args, env, ports, mounts, 4, 2, 2, 2, 600000, check, 2, 5000, 60000 };
    return t;
}

static void test_round_trips(void) {
    static const uint8_t signature[] = { 1, 2, 3 };
    at_recovery          chain[]     = {
        { "prod", 1, 0xb2, 0xa1, { 9 }, 1000, signature, 3 },
        { "prod", 2, 0xc3, 0xb2, { 0 }, 2000, signature, 3 }
    };
    at_hello hello = { AT_ROLE_WORKER, "node-1", 0x1122334455667788ull, 1, 0, { 0 }, 0xc3, 2, 0xb2, chain, 2, 7, 0, 1, { 0 } }, hello2;
    ROUND_TRIP(hello, &hello, &hello2);
    CHECK(hello2.role == AT_ROLE_WORKER && hello2.epoch == hello.epoch && hello2.standby);
    CHECK(!strcmp(hello2.id, "node-1") && hello2.containers == 7 && !hello2.recover && hello2.with_blocks);
    CHECK(hello2.instance == 0xc3 && hello2.generation == 2 && hello2.from == 0xb2 && hello2.nchain == 2 && hello2.chain[1].instance == 0xc3);

    /* Its chain has a statement for each recovery. */
    hello.nchain = 1;
    at_buf wrong = { 0 };
    CHECK(at_encode_hello(&wrong, &hello) == AT_ERR_INVALID);
    at_buf_free(&wrong);

    at_welcome welcome = { 7, 3, 0, 0, NULL, 0, NULL, 0 }, welcome2;
    ROUND_TRIP(welcome, &welcome, &welcome2);
    at_master masters[] = {
        { "m1", "10.0.0.1:7400", "10.0.0.1:7401", 1, AT_MASTER_DOWN },
        { "m2", "10.0.0.2:7400", "",              0, AT_MASTER_DOWN }
    };
    at_welcome recovered = { 7, 3, 0xc3, 2, chain, 2, masters, 2 };
    ROUND_TRIP(welcome, &recovered, &welcome2);
    CHECK(welcome2.instance == 0xc3 && welcome2.nchain == 2 && welcome2.chain[1].previous == 0xb2 && welcome2.chain[0].blocks[0] == 9);
    CHECK(welcome2.nmasters == 2 && !strcmp(welcome2.masters[1].addr, "10.0.0.2:7400"));
    CHECK(welcome2.chain[1].signature_len == 3 && !strcmp(welcome2.chain[0].cluster, "prod"));

    /* A chain must have one statement for each recovery, and each must say
     * which instance it makes and follows. */
    at_buf b         = { 0 };
    recovered.nchain = 1;
    CHECK(at_encode_welcome(&b, &recovered) == AT_ERR_INVALID);
    recovered.nchain            = 2;
    recovered.chain[0].previous = 0;
    CHECK(at_encode_welcome(&b, &recovered) == AT_ERR_INVALID);
    at_buf_free(&b);

    at_reject reject = { AT_REJECT_NOT_LEADER, "10.0.0.2:7400", NULL }, reject2;
    ROUND_TRIP(reject, &reject, &reject2);
    CHECK(!strcmp(reject2.leader, "10.0.0.2:7400") && !strcmp(reject2.message, ""));

    at_task_status statuses[] = {
        { { "services", "web-1" }, AT_TASK_RUNNING, 0,  "",              AT_HEALTH_GOOD },
        { { "batch", "job-9" },    AT_TASK_EXITED,  -1, "out of memory", AT_HEALTH_BAD  },
    };
    at_task_status status2;
    ROUND_TRIP(task_status, &statuses[1], &status2);
    CHECK(status2.health == AT_HEALTH_BAD && status2.exit_code == -1 && status2.state == AT_TASK_EXITED);

    const char    *volumes[]    = { "config", "data" };
    at_resources   total        = { 8000, 1ull << 34 };
    const char    *attributes[] = { "rack=a", "disk=ssd" };
    at_node_report report       = { "linux", "amd64", total, statuses, 2, volumes, 2, "10.0.0.1", attributes, 2 }, report2;
    ROUND_TRIP(node_report, &report, &report2);
    CHECK(report2.ntasks == 2 && !strcmp(report2.tasks[1].task.id, "job-9"));
    CHECK(report2.nvolumes == 2 && !strcmp(report2.volumes[1], "data"));
    CHECK(!strcmp(report2.address, "10.0.0.1") && report2.nattributes == 2 && !strcmp(report2.attributes[1], "disk=ssd"));

    /* An attribute is name=value, both IDs, and not one that every node has. */
    const char *bad_attributes[] = { "rack", "=a", "rack=", "Rack=a", "rack=A", "node=x", "os=linux", "arch=arm64" };
    for (size_t i = 0; i < sizeof bad_attributes / sizeof *bad_attributes; i++) {
        at_buf out         = { 0 };
        report.attributes  = &bad_attributes[i];
        report.nattributes = 1;
        CHECK(!at_attribute_valid(bad_attributes[i]) && at_encode_node_report(&out, &report) != AT_OK);
        at_buf_free(&out);
    }
    CHECK(at_attribute_valid("rack=a") && at_attribute_valid("nodes=x.1"));
    report.nattributes = 0;
    report.ntasks      = 0;
    ROUND_TRIP(node_report, &report, &report2);

    at_task_start start = { "services", sample_task() }, start2;
    ROUND_TRIP(task_start, &start, &start2);
    CHECK(start2.task.nargs == 4 && !strcmp(start2.task.args[2], "daemon off;"));
    CHECK(start2.task.ports[1].host == 5353 && start2.task.ports[1].protocol == AT_UDP);
    CHECK(start2.task.resources.cpu_milli == 1500 && start2.task.resources.memory == 1ull << 33);

    CHECK(start2.task.ports[0].local && !start2.task.ports[1].local && start2.task.stop_ms == 600000);
    CHECK(start2.task.ncheck == 2 && !strcmp(start2.task.check[1], "x") && start2.task.check_ms == 5000 && start2.task.grace_ms == 60000);
    CHECK(start2.task.nmounts == 2 && !strcmp(start2.task.mounts[1].path, "/etc/app") && start2.task.mounts[1].read_only);

    at_task_ref ref = { "services", "web-1" }, ref2;
    ROUND_TRIP(task_ref, &ref, &ref2);

    at_placement placements[] = {
        { "node-1", sample_task() },
        { "node-2", sample_task() }
    };
    at_condition conditions[] = {
        { AT_IF_GROUP_ABSENT, "node-1", "web" }
    };
    at_claim claim = { 42, placements, conditions, 2, 1 }, claim2;
    ROUND_TRIP(claim, &claim, &claim2);
    CHECK(claim2.seq == 42 && claim2.nplacements == 2 && claim2.nconditions == 1);
    CHECK(!strcmp(claim2.placements[1].node, "node-2") && !strcmp(claim2.placements[1].task.env[0], "A=1"));

    at_execute execute = {
        43, { "node-2", sample_task() }
    },
               execute2;
    ROUND_TRIP(execute, &execute, &execute2);
    CHECK(execute2.seq == 43 && !strcmp(execute2.placement.node, "node-2") && !strcmp(execute2.placement.task.image, execute.placement.task.image));

    at_claim_result result = { 42, 1001, AT_CLAIM_NO_FIT, 1, "node-2 is full" }, result2;
    ROUND_TRIP(claim_result, &result, &result2);
    CHECK(result2.code == AT_CLAIM_NO_FIT && result2.index == 1 && result2.revision == 1001);

    at_resources  used    = { 500, 1 << 20 };
    at_taken_port taken[] = {
        { 53, AT_UDP },
        { 80, AT_TCP }
    };
    at_node_info node = { 7, "node-1", AT_NODE_DOWN, "linux", "x86_64", total, used, volumes, 1, taken, 2, "fe80::1", attributes, 1 }, node2;
    ROUND_TRIP(node_info, &node, &node2);
    CHECK(node2.nattributes == 1 && !strcmp(node2.attributes[0], "rack=a"));
    CHECK(node2.status == AT_NODE_DOWN && node2.used.cpu_milli == 500);
    CHECK(node2.nports == 2 && node2.ports[0].protocol == AT_UDP && node2.ports[1].port == 80);
    CHECK(!strcmp(node2.address, "fe80::1"));
    at_port open[] = {
        { 8080, 80, AT_TCP, 1 }
    };
    at_buf bad   = { 0 };
    node.address = "x/y";
    CHECK(at_encode_node_info(&bad, &node) != AT_OK);
    at_buf_free(&bad);
    at_task_info info = { 8, statuses[1], "web", "node-1", "nginx", used, 1, open, 1, 1, 1 }, info2;
    ROUND_TRIP(task_info, &info, &info2);
    CHECK(!strcmp(info2.status.message, "out of memory") && !strcmp(info2.node, "node-1") && info2.stopping && info2.doubtful && info2.taken_over);
    at_document doc = { "services", (const uint8_t *)"{\0}", 3 }, doc2;
    ROUND_TRIP(document, &doc, &doc2);
    CHECK(doc2.len == 3);
    at_log_request ask = {
        { "cli", "a" },
        100
    },
                   ask2;
    ROUND_TRIP(log_request, &ask, &ask2);
    at_log_lines lines = { 1, (const uint8_t *)"x\n", 2 }, lines2;
    ROUND_TRIP(log_lines, &lines, &lines2);
    CHECK(ask2.lines == 100 && lines2.ok && lines2.len == 2);
    at_login login = { "ghcr.io", "alice", "secret", AT_LOGIN_AWS }, login2;
    ROUND_TRIP(login, &login, &login2);
    CHECK(!strcmp(login2.registry, "ghcr.io") && !strcmp(login2.username, "alice") && !strcmp(login2.password, "secret") && login2.kind == AT_LOGIN_AWS);
    at_synced synced = { 99 }, synced2;
    ROUND_TRIP(synced, &synced, &synced2);
    at_recovery_state recovery = { 2, 1 }, recovery2;
    ROUND_TRIP(recovery_state, &recovery, &recovery2);
    CHECK(recovery2.generation == 2 && recovery2.recovering);
    at_manager_status manager = { "batch", AT_MANAGER_REMOVED }, manager2;
    ROUND_TRIP(manager_status, &manager, &manager2);
    CHECK(strcmp(manager2.id, "batch") == 0 && manager2.status == AT_MANAGER_REMOVED);
}

static void test_invalid(void) {
    at_buf      b     = { 0 };
    const char *bad[] = { "", "-a", ".a", "Web", "a b", "a/b", NULL,
                          "a123456789012345678901234567890123456789012345678901234567890123" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(!at_id_valid(bad[i]));
        at_hello m = { AT_ROLE_WORKER, bad[i], 0, 0, 0, { 0 }, 0, 0, 0, NULL, 0, 0, 0, 0, { 0 } };
        CHECK(at_encode_hello(&b, &m) == AT_ERR_INVALID);
    }
    CHECK(at_id_valid("a12345678901234567890123456789012345678901234567890123456789012"));

    at_hello role = { 5, "a", 0, 0, 0, { 0 }, 0, 0, 0, NULL, 0, 0, 0, 0, { 0 } };
    CHECK(at_encode_hello(&b, &role) == AT_ERR_INVALID);
    at_welcome zero = { 0 };
    CHECK(at_encode_welcome(&b, &zero) == AT_ERR_INVALID);

    at_claim empty = { 0 };
    CHECK(at_encode_claim(&b, &empty) == AT_ERR_INVALID);

    /* A task that a person runs has a number, a node and a task. */
    at_execute run = {
        0, { "node-1", sample_task() }
    };
    CHECK(at_encode_execute(&b, &run) == AT_ERR_INVALID);
    run.seq            = 1;
    run.placement.node = "Node 1";
    CHECK(at_encode_execute(&b, &run) == AT_ERR_INVALID);
    run.placement.node       = "node-1";
    run.placement.task.image = "";
    CHECK(at_encode_execute(&b, &run) == AT_ERR_INVALID);
    at_placement p     = { "node-1", sample_task() };
    at_claim     claim = { 1, &p, NULL, 1, 0 };
    p.task.image       = "";
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task                     = sample_task();
    p.task.resources.cpu_milli = 0;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task                  = sample_task();
    p.task.resources.memory = AT_MIN_MEMORY - 1;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task        = sample_task();
    at_port port  = { 0, 80, AT_TCP, 0 };
    p.task.ports  = &port;
    p.task.nports = 1;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task         = sample_task();
    at_mount mount = { "data", "relative", 0 };
    p.task.mounts  = &mount;
    p.task.nmounts = 1;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    mount.path = "/";
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task         = sample_task();
    p.task.stop_ms = AT_MAX_STOP_MS + 1;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    p.task          = sample_task();
    p.task.check_ms = 0;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);
    claim.nplacements = AT_MAX_PLACEMENTS + 1;
    CHECK(at_encode_claim(&b, &claim) == AT_ERR_INVALID);

    /* Another version is told apart from garbage. */
    at_hello hello = { AT_ROLE_WORKER, "node", 0, 0, 0, { 0 }, 0, 0, 0, NULL, 0, 0, 0, 0, { 0 } }, out;
    CHECK(at_encode_hello(&b, &hello) == AT_OK);
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_OK && out.version == AT_PROTOCOL_VERSION);
    b.data[5]++;
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_ERR_VERSION);
    b.data[0]++;
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_ERR_INVALID);

    /* The oldest language can still be spoken; the one before that not. */
    hello.version = AT_PROTOCOL_OLDEST;
    CHECK(at_encode_hello(&b, &hello) == AT_OK);
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_OK && out.version == AT_PROTOCOL_OLDEST);
    b.data[5]--;
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_ERR_VERSION && out.version == AT_PROTOCOL_OLDEST - 1);
    hello.version = 0;

    /* A NUL inside a string cannot smuggle in a shorter one. */
    CHECK(at_encode_hello(&b, &hello) == AT_OK);
    for (size_t i = 0; i < b.len; i++) {
        if (b.data[i] == 'o') {
            b.data[i] = 0;
        }
    }
    CHECK(at_decode_hello(&arena, b.data, b.len, &out) == AT_ERR_INVALID);
    at_buf_free(&b);
}

static void test_transitions(void) {
    for (int from = 0; from <= 7; from++) {
        for (int to = 0; to <= 7; to++) {
            int valid = from >= 1 && from <= 6 && to >= 1 && to <= 6;
            int want  = !valid                                 ? AT_TRANSITION_INVALID
                        : from == to                           ? AT_TRANSITION_SAME
                        : from <= AT_TASK_RUNNING && to > from ? AT_TRANSITION_CHANGED
                                                               : AT_TRANSITION_INVALID;
            CHECK(at_task_transition(from, to) == want);
        }
    }
    CHECK(!strcmp(at_task_state_name(AT_TASK_LOST), "lost"));
}

static void test_fence(void) {
    at_fence *f = at_fence_create();
    uint64_t  e = 0;
    CHECK(f);
    CHECK(at_fence_admit(f, AT_ROLE_MANAGER, "web", 0, &e) == AT_OK && e == 1);
    CHECK(at_fence_admit(f, AT_ROLE_MANAGER, "web", 1, &e) == AT_OK && e == 1); /* resume */
    CHECK(at_fence_admit(f, AT_ROLE_MANAGER, "web", 0, &e) == AT_OK && e == 2); /* takeover */
    CHECK(at_fence_admit(f, AT_ROLE_MANAGER, "web", 1, &e) == AT_ERR_FENCED);
    CHECK(!at_fence_current(f, AT_ROLE_MANAGER, "web", 1));
    CHECK(at_fence_current(f, AT_ROLE_MANAGER, "web", 2));
    /* Identities are independent. */
    CHECK(at_fence_admit(f, AT_ROLE_WORKER, "web", 0, &e) == AT_OK && e == 1);
    CHECK(!at_fence_current(f, AT_ROLE_WORKER, "other", 1));
    /* After a master loses its state, the newest instance still wins. */
    CHECK(at_fence_admit(f, AT_ROLE_WORKER, "n", 4, &e) == AT_OK && e == 4);
    CHECK(at_fence_admit(f, AT_ROLE_WORKER, "n", 5, &e) == AT_OK && e == 5);
    CHECK(at_fence_admit(f, AT_ROLE_WORKER, "n", 4, &e) == AT_ERR_FENCED);
    /* Survives growing: each is still found, and they are listed in the
     * order in which they came. */
    for (int i = 0; i < 1000; i++) {
        char id[16];
        snprintf(id, sizeof id, "node-%d", i);
        CHECK(at_fence_admit(f, AT_ROLE_WORKER, id, 0, &e) == AT_OK && e == 1);
    }
    for (int i = 0; i < 1000; i++) {
        char        id[16];
        int         role;
        const char *listed;
        snprintf(id, sizeof id, "node-%d", i);
        CHECK(at_fence_current(f, AT_ROLE_WORKER, id, 1) && !at_fence_current(f, AT_ROLE_MANAGER, id, 1));
        CHECK(at_fence_get(f, (size_t)i + 3, &role, &listed, &e) && role == AT_ROLE_WORKER && !strcmp(listed, id));
    }
    CHECK(at_fence_current(f, AT_ROLE_MANAGER, "web", 2) && at_fence_current(f, AT_ROLE_WORKER, "n", 5));
    at_fence_free(f);
}

static void test_masters(void) {
    at_buf    b       = { 0 };
    at_arena  owner   = { 0 };
    at_master items[] = {
        { "m1", "10.0.0.1:7400", "10.0.0.1:7401", 1, AT_MASTER_LEADER },
        { "m2", "[::1]:7400",    "[::1]:7411",    0, AT_MASTER_DOWN   }
    };
    at_master_list   list   = { 1ull << 63, items, 2 }, list2;
    at_join          join   = { 42, "", 7400, "10.0.0.3:7401" }, join2;
    at_master_api    api    = { "10.0.0.3:7402" }, api2;
    at_master_result result = { 0, "no" }, result2;
    CHECK(at_encode_master_list(&b, &list) == AT_OK && at_decode_master_list(&owner, b.data, b.len, &list2) == AT_OK);
    CHECK(list2.cluster == list.cluster && list2.nmasters == 2 && !list2.masters[1].voter);
    CHECK(strcmp(list2.masters[0].addr, "10.0.0.1:7400") == 0 && list2.masters[0].status == AT_MASTER_LEADER);
    CHECK(strcmp(list2.masters[0].api, "10.0.0.1:7401") == 0 && strcmp(list2.masters[1].api, "[::1]:7411") == 0);
    CHECK(at_encode_join(&b, &join) == AT_OK && at_decode_join(&owner, b.data, b.len, &join2) == AT_OK);
    CHECK(join2.instance == 42 && !*join2.addr && join2.port == 7400 && strcmp(join2.api, "10.0.0.3:7401") == 0);
    CHECK(at_encode_master_api(&b, &api) == AT_OK && at_decode_master_api(&owner, b.data, b.len, &api2) == AT_OK);
    CHECK(strcmp(api2.api, "10.0.0.3:7402") == 0);
    CHECK(at_encode_master_result(&b, &result) == AT_OK && at_decode_master_result(&owner, b.data, b.len, &result2) == AT_OK);
    CHECK(!result2.ok && strcmp(result2.message, "no") == 0);

    at_entry entries[] = {
        { 3, AT_ENTRY_RECORD, (const uint8_t *)"abc", 3 },
        { 4, AT_ENTRY_EMPTY,  NULL,                   0 }
    };
    at_raft_message m = { .kind = AT_RAFT_APPEND, .to = "m2", .cluster = 7, .term = 4, .index = 9, .log_term = 3, .commit = 8, .entries = entries, .nentries = 2 }, m2;
    CHECK(at_encode_raft_message(&b, &m) == AT_OK && at_decode_raft_message(&owner, b.data, b.len, &m2) == AT_OK);
    CHECK(strcmp(m2.to, "m2") == 0 && m2.cluster == 7 && m2.index == 9 && m2.commit == 8 && m2.nentries == 2);
    CHECK(m2.entries[0].len == 3 && memcmp(m2.entries[0].data, "abc", 3) == 0 && m2.entries[1].term == 4);
    CHECK(at_decode_raft_message(&owner, b.data, b.len - 1, &m2) != AT_OK);
    at_arena_free(&owner);
    at_buf_free(&b);
}

static void test_managers(void) {
    at_arena        owner   = { 0 };
    at_buf          b       = { 0 };
    at_manager_info items[] = {
        { "batch",    1, 3, { 500, 1ull << 40 } },
        { "services", 0, 0, { 0, 0 }            }
    };
    at_manager_list list = { items, 2 }, list2;
    CHECK(at_encode_manager_list(&b, &list) == AT_OK && at_decode_manager_list(&owner, b.data, b.len, &list2) == AT_OK);
    CHECK(list2.nmanagers == 2 && list2.managers[0].connected && list2.managers[0].ntasks == 3 && list2.managers[0].used.memory == 1ull << 40);
    CHECK(strcmp(list2.managers[1].id, "services") == 0 && !list2.managers[1].connected);
    CHECK(at_decode_manager_list(&owner, b.data, b.len - 1, &list2) != AT_OK);

    at_block_info blocks[] = {
        { "n1", 1, 1ull << 33, "alice", 2, 3 },
        { "n1", 0, 0,          "bob",   0, 0 }
    };
    at_block_list all = { blocks, 2 }, all2;
    CHECK(at_encode_block_list(&b, &all) == AT_OK && at_decode_block_list(&owner, b.data, b.len, &all2) == AT_OK && all2.nblocks == 2);
    CHECK(all2.blocks[0].blocked && all2.blocks[0].until == 1ull << 33 && strcmp(all2.blocks[0].by, "alice") == 0 && all2.blocks[0].by_made == 2 && all2.blocks[0].at == 3);
    CHECK(!all2.blocks[1].blocked && strcmp(all2.blocks[1].id, "n1") == 0);

    /* Signed blocks, with the certificates of who signed them. */
    static const uint8_t sig[] = { 7, 8 }, der[] = { 9 };
    at_block             signed_blocks[] = {
        { "prod", "n1", 1, 100, 99, { 1 }, sig, 2 },
        { "prod", "n2", 0, 0,   98, { 2 }, sig, 2 }
    };
    at_cert      cert = { der, 1 };
    at_block_set set  = { signed_blocks, 2, &cert, 1 }, set2;
    CHECK(at_encode_block_set(&b, &set) == AT_OK && at_decode_block_set(&owner, b.data, b.len, &set2) == AT_OK);
    CHECK(set2.nblocks == 2 && set2.ncerts == 1 && set2.blocks[0].until == 100 && set2.blocks[1].admin[0] == 2 && set2.certs[0].data[0] == 9);
    set.blocks[1].until = 5; /* an unblock blocks nothing */
    CHECK(at_encode_block_set(&b, &set) == AT_ERR_INVALID);
    at_arena_free(&owner);
    at_buf_free(&b);
}

int main(void) {
    test_managers();
    test_masters();
    test_round_trips();
    test_invalid();
    test_transitions();
    test_fence();
    at_arena_free(&arena);
    puts("test_msg ok");
    return 0;
}
