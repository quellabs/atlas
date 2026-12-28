#include "check.h"
#include "core/util.h"
#include "manager/lines.h"

#include <string.h>

static at_buf out;

/* Checks what has been told, and starts anew. */
static int told(const char *line) {
    int same = out.len == strlen(line) && memcmp(out.data, line, out.len) == 0;
    if (!same) {
        fprintf(stderr, "told: %.*s", (int)out.len, (const char *)out.data);
    }
    out.len = 0;
    return same;
}

static at_ask a;

static int ask(const char *line) {
    at_ask_free(&a);
    int ok = at_ask_parse(&a, line, strlen(line));
    CHECK(ok == !*a.error);
    return ok;
}

static void test_telling(void) {
    at_line_ready(&out);
    CHECK(told("{\"ready\":{}}\n"));

    const char   *volumes[]    = { "data" };
    const char   *attributes[] = { "rack=a" };
    at_taken_port ports[]      = {
        { 80, AT_TCP },
        { 53, AT_UDP }
    };
    at_node_info node = {
        1, "n1", AT_NODE_UP, "linux", "amd64", { 4000, 1000 },
             { 500,  2000 },
             volumes, 1, ports, 2, "10.0.0.1", attributes, 1
    };
    at_line_node(&out, &node);
    CHECK(told("{\"node\":{\"id\":\"n1\",\"status\":\"up\",\"os\":\"linux\",\"arch\":\"amd64\",\"cpu\":4.0,\"memory\":1000,"
               "\"free\":{\"cpu\":3.5,\"memory\":0},\"attributes\":{\"rack\":\"a\"},\"volumes\":[\"data\"],\"ports\":[\"80\",\"53/udp\"],\"address\":\"10.0.0.1\"}}\n"));

    at_port open[] = {
        { 8080, 80, AT_TCP, 0 },
        { 53,   53, AT_UDP, 1 }
    };
    at_task_info task = {
        1, { { "batch", "j1" }, AT_TASK_RUNNING, 0, "", AT_HEALTH_GOOD },
         "g", "n1", "nginx", { 100, 64 },
         0, open, 2, 0, 0
    };
    at_line_task(&out, &task);
    CHECK(told("{\"task\":{\"id\":\"j1\",\"owner\":\"batch\",\"group\":\"g\",\"node\":\"n1\",\"image\":\"nginx\",\"cpu\":0.1,\"memory\":64,\"ports\":[\"8080:80\",\"53:53/udp/local\"],"
               "\"state\":\"running\",\"ended\":false,\"stopping\":false,\"health\":\"good\",\"message\":\"\"}}\n"));
    task.status.state     = AT_TASK_EXITED;
    task.status.exit_code = 3;
    task.status.health    = AT_HEALTH_UNCHECKED;
    task.stopping         = 1;
    at_line_task(&out, &task);
    CHECK(told("{\"task\":{\"id\":\"j1\",\"owner\":\"batch\",\"group\":\"g\",\"node\":\"n1\",\"image\":\"nginx\",\"cpu\":0.1,\"memory\":64,\"ports\":[\"8080:80\",\"53:53/udp/local\"],"
               "\"state\":\"exited\",\"ended\":true,\"stopping\":true,\"exit_code\":3,\"message\":\"\"}}\n"));
    task.taken_over = 1;
    at_line_task(&out, &task);
    CHECK(told("{\"task\":{\"id\":\"j1\",\"owner\":\"batch\",\"group\":\"g\",\"node\":\"n1\",\"image\":\"nginx\",\"cpu\":0.1,\"memory\":64,\"ports\":[\"8080:80\",\"53:53/udp/local\"],"
               "\"state\":\"exited\",\"ended\":true,\"stopping\":true,\"taken_over\":true,\"exit_code\":3,\"message\":\"\"}}\n"));

    /* A cluster that was recovered says so. */
    at_recovery_state recovery = { 2, 1 };
    at_line_recovery(&out, &recovery);
    CHECK(told("{\"recovery\":{\"generation\":2,\"state\":\"recovering\"}}\n"));
    recovery.recovering = 0;
    at_line_recovery(&out, &recovery);
    CHECK(told("{\"recovery\":{\"generation\":2,\"state\":\"done\"}}\n"));

    /* Whether a manager is connected to the leader, away or removed. */
    at_manager_status manager = { "batch", AT_MANAGER_AWAY };
    at_line_manager(&out, &manager);
    CHECK(told("{\"manager\":{\"id\":\"batch\",\"status\":\"away\"}}\n"));
    manager.status = AT_MANAGER_REMOVED;
    at_line_manager(&out, &manager);
    CHECK(told("{\"manager\":{\"id\":\"batch\",\"status\":\"removed\"}}\n"));
}

static void test_telling_text(void) {
    at_line_text(&out, "document", "a\nb", 3);
    CHECK(told("{\"document\":\"a\\nb\"}\n"));
    at_line_text(&out, "document", NULL, 0);
    CHECK(told("{\"document\":\"\"}\n"));

    /* What is not valid UTF-8 cannot harm the program. */
    at_line_log(&out, "j1", 1, "caf\xc3\xa9 \xff!", 8);
    CHECK(told("{\"log\":{\"task\":\"j1\",\"text\":\"caf\\u00E9 \\uFFFD!\"}}\n"));
    at_line_log(&out, "j1", 0, "no", 2);
    CHECK(told("{\"log\":{\"task\":\"j1\",\"error\":\"no\"}}\n"));

    at_line_claim(&out, "7", at_claim_reason(AT_CLAIM_ACCEPTED), NULL, "");
    CHECK(told("{\"claim\":{\"id\":7,\"accepted\":true}}\n"));
    at_line_claim(&out, "\"x\"", at_claim_reason(AT_CLAIM_PORT_TAKEN), "j1", "why");
    CHECK(told("{\"claim\":{\"id\":\"x\",\"accepted\":false,\"reason\":\"port_taken\",\"message\":\"why\",\"task\":\"j1\"}}\n"));
    for (int code = 1; code < AT_CLAIM_CODES; code++) {
        CHECK(at_claim_reason(code));
    }
}

static void test_claims(void) {
    CHECK(ask("{\"claim\":{\"id\":1,\"tasks\":[{\"id\":\"j1\",\"node\":\"n1\",\"image\":\"x\"}]}}"));
    CHECK(a.kind == AT_ASK_CLAIM && !strcmp(a.id, "1") && a.claim.nplacements == 1 && !a.claim.nconditions);
    const at_placement *p = a.claim.placements;
    CHECK(!strcmp(p->node, "n1") && !strcmp(p->task.id, "j1") && !strcmp(p->task.group, "") && !strcmp(p->task.image, "x"));
    CHECK(p->task.resources.cpu_milli == 100 && p->task.resources.memory == 64u << 20);

    CHECK(ask("{\"claim\":{\"id\":\"a\\\"b\",\"tasks\":[{\"id\":\"j1\",\"node\":\"n1\",\"group\":\"g\",\"image\":\"x\",\"cpu\":0.5,\"memory\":16777216,"
              "\"args\":[\"a\"],\"env\":{\"A\":\"b\"},\"ports\":[\"80:80\"],\"mounts\":[\"data:/d\"],\"health\":\"true\"},"
              "{\"id\":\"j2\",\"node\":\"n2\",\"image\":\"y\",\"memory\":\"16m\"}],\"unless\":[{\"node\":\"n1\",\"group\":\"g\"}]}}\r"));
    p = a.claim.placements;
    CHECK(!strcmp(a.id, "\"a\\\"b\"") && a.claim.nplacements == 2 && a.claim.nconditions == 1 && !strcmp(a.claim.conditions[0].group, "g"));
    CHECK(p[0].task.resources.memory == p[1].task.resources.memory && p[0].task.nargs == 1 && p[0].task.nports == 1 && p[0].task.ncheck == 3);
    a.claim.seq = 1;
    at_buf b    = { 0 };
    CHECK(at_encode_claim(&b, &a.claim) == AT_OK);
    at_buf_free(&b);

    /* No digit of a large number is lost. */
    CHECK(ask("{\"claim\":{\"id\":1,\"tasks\":[{\"id\":\"j1\",\"node\":\"n1\",\"image\":\"x\",\"cpu\":1234.567}]}}"));
    CHECK(a.claim.placements[0].task.resources.cpu_milli == 1234567);
}

static void test_asking(void) {
    CHECK(ask("{\"stop\":\"j1\"}") && a.kind == AT_ASK_STOP && !strcmp(a.text, "j1"));
    CHECK(ask("{\"seen\":\"j1\"}") && a.kind == AT_ASK_SEEN);
    CHECK(ask("{\"log\":{\"task\":\"j1\"}}") && a.kind == AT_ASK_LOG && a.lines == 100);
    CHECK(ask("{\"log\":{\"task\":\"j1\",\"lines\":5}}") && a.lines == 5);
    CHECK(ask("{\"document\":\"x\"}") && a.kind == AT_ASK_DOCUMENT && a.len == 1);
}

static void test_mistakes(void) {
    static const char *const lines[] = {
        "", "x", "[]", "{}", "null", "{\"x\":1}", "{\"stop\":\"a\",\"seen\":\"a\"}",
        "{\"stop\":1}", "{\"stop\":\"A/b\"}", "{\"seen\":{}}", "{\"document\":\"\"}", "{\"document\":1}", "{\"document\":[1]}",
        "{\"log\":\"a\"}", "{\"log\":{\"task\":\"a\",\"lines\":0}}", "{\"log\":{\"task\":\"a\",\"x\":1}}", "{\"log\":{\"task\":\"a\",\"lines\":99999}}",
        "{\"claim\":1}", "{\"claim\":{\"tasks\":[]}}"
    };
    for (size_t i = 0; i < sizeof lines / sizeof *lines; i++) {
        CHECK(!ask(lines[i]) && !a.id);
    }

    /* These get an answer, as they say which claim they are. */
    static const char *const claims[] = {
        "", "\"tasks\":[]", "\"tasks\":{}", "\"tasks\":[1]", "\"tasks\":[{}]", "\"tasks\":[{\"id\":\"a\",\"image\":\"x\"}]",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\"}]", "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\",\"z\":1}]",
        "\"tasks\":[{\"id\":\"A\",\"node\":\"n\",\"image\":\"x\"}]", "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\",\"group\":1}]",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\",\"memory\":1}]",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\",\"env\":{\"A\":\"b\"},\"cpu\":\"x\"}]",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\"}],\"more\":1",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\"}],\"unless\":1",
        "\"tasks\":[{\"id\":\"a\",\"node\":\"n\",\"image\":\"x\"}],\"unless\":[{\"node\":\"n\"}]"
    };
    for (size_t i = 0; i < sizeof claims / sizeof *claims; i++) {
        char line[512];
        snprintf(line, sizeof line, "{\"claim\":{\"id\":1%s%s}}", *claims[i] ? "," : "", claims[i]);
        CHECK(!ask(line) && a.id);
    }
}

int main(void) {
    test_telling();
    test_telling_text();
    test_claims();
    test_asking();
    test_mistakes();
    at_ask_free(&a);
    at_buf_free(&out);
    puts("test_manager ok");
    return 0;
}
