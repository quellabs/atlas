#include "check.h"
#include "cli/config.h"

#include <string.h>

static at_config c;

static int parse(const char *part, const char *text) {
    char error[256] = "";
    at_config_free(&c);
    int ok = at_config_parse(&c, part, "/etc", text, strlen(text), error, sizeof error);
    CHECK(ok == !*error);
    return ok;
}

/* Checks the options, separated by spaces. */
static int are(const char *options) {
    char all[1024] = "";
    for (int i = 0; i < c.n; i++) {
        strcat(strcat(all, i ? " " : ""), c.args[i]);
    }
    return strcmp(all, options) == 0 && (!c.n || !c.args[c.n]);
}

static void test_valid(void) {
    CHECK(parse("agent", "{ // comment\n\"name\": \"n\", \"masters\": [\"a:1\", \"b:2\"], \"cpu\": 0.5, \"keep\": 600, \"volumes\": {\"x\": \"/y\"},}"));
    CHECK(are("--name n --master a:1 --master b:2 --cpu 0.5 --keep 600 --volume x=/y"));
    const char *cpu = at_config_option(&c, "--cpu");
    CHECK(cpu && !strcmp(cpu, "0.5") && !at_config_option(&c, "--tls"));

    CHECK(parse("scheduler", "{\"standby\": true, \"id\": \"s\"}") && are("--standby --id s"));
    CHECK(parse("scheduler", "{\"standby\": false}") && are(""));
    CHECK(parse("master", "{}") && are(""));

    /* Certificates are next to the file. */
    CHECK(parse("master", "{\"tls\": \"m1\"}") && are("--tls /etc/m1"));
    CHECK(parse("master", "{\"tls\": \"/m1\"}") && are("--tls /m1"));
}

static void test_invalid(void) {
    static const char *const files[] = {
        "",
        "[]",
        "{\"x\": 1}",
        "{\"listen\": \"a\"}", /* that is for a master */
        "{\"name\": true}",
        "{\"name\": \"a\", \"name\": \"b\"}",
        "{\"masters\": \"a:1\"}",
        "{\"masters\": [1]}",
        "{\"masters\": {\"a\": \"b\"}}",
        "{\"volumes\": [\"a=b\"]}",
        "{\"volumes\": {\"a\": 1}}",
        "{\"tls\": 1}",
    };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        CHECK(!parse("agent", files[i]));
    }
    CHECK(!parse("scheduler", "{\"standby\": 1}"));
}

int main(void) {
    test_valid();
    test_invalid();
    at_config_free(&c);
    printf("test_config ok\n");
    return 0;
}
