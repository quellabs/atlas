#include "check.h"
#include "cli/config.h"

#include <string.h>

static int parse(const char *part, const char *text) {
    char error[256] = "";
    int  ok         = at_config_parse(part, "/etc", text, strlen(text), error, sizeof error);
    CHECK(ok == !*error);
    return ok;
}

/* Checks a setting that is text. */
static int text_is(const char *key, const char *text) {
    const char *v = at_config_text(key);
    return text ? v && strcmp(v, text) == 0 : !v;
}

static void test_valid(void) {
    const char *name = NULL;
    CHECK(parse("worker", "{ // comment\n\"name\": \"n\", \"masters\": [\"a:1\", \"b:2\"], \"cpu\": 0.5, \"keep\": 600, \"volumes\": {\"x\": \"/y\", \"z\": \"/w\"},}"));
    CHECK(text_is("name", "n") && text_is("cpu", "0.5") && text_is("keep", "600") && text_is("memory", NULL));
    CHECK(at_config_count("masters") == 2 && strcmp(at_config_item("masters", 1, NULL), "b:2") == 0);
    CHECK(at_config_count("volumes") == 2 && strcmp(at_config_item("volumes", 1, &name), "/w") == 0 && strcmp(name, "z") == 0);
    CHECK(at_config_count("dns") == 0);

    CHECK(parse("supervisor", "{\"standby\": true, \"id\": \"s\"}") && at_config_switch("standby") && text_is("id", "s"));
    CHECK(parse("supervisor", "{\"standby\": false}") && !at_config_switch("standby") && text_is("id", NULL));
    CHECK(parse("worker", "{\"address\": \"a\", \"dns\": [\"b\"]}") && text_is("address", "a") && at_config_count("dns") == 1);
    CHECK(parse("worker", "{\"runtime\": \"docker\"}") && text_is("runtime", "docker"));
    CHECK(parse("master", "{}") && text_is("listen", NULL) && !at_config_switch("new_cluster"));
    CHECK(parse("master", "{\"compact\": \"4m\", \"new_cluster\": true}") && text_is("compact", "4m") && at_config_switch("new_cluster"));
    CHECK(parse("master", "{\"master\": \"10.0.0.1:7400\"}") && text_is("master", "10.0.0.1:7400")); /* the first master */

    /* Certificates, the journal and the services are next to the file. */
    CHECK(parse("master", "{\"tls\": \".\", \"journal\": \"j\"}") && strcmp(at_config_path("tls"), "/etc/.") == 0 && strcmp(at_config_path("journal"), "/etc/j") == 0);
    CHECK(parse("master", "{\"tls\": \"/m1\"}") && strcmp(at_config_path("tls"), "/m1") == 0);
    CHECK(parse("supervisor", "{\"services\": \"s.json\"}") && strcmp(at_config_path("services"), "/etc/s.json") == 0);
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
        CHECK(!parse("worker", files[i]));
        CHECK(text_is("name", NULL)); /* nothing is kept of it */
    }
    CHECK(!parse("supervisor", "{\"standby\": 1}"));
    CHECK(!parse("supervisor", "{\"web\": false}")); /* there is no such setting */
    CHECK(!parse("master", "{\"compact\": true}"));
    CHECK(!parse("master", "{\"masters\": [\"10.0.0.1:7400\"]}")); /* one master, not a list: the journal has them */
    CHECK(!parse("master", "{\"master\": [\"10.0.0.1:7400\"]}"));
}

int main(void) {
    test_valid();
    test_invalid();
    at_config_clear();
    printf("test_config ok\n");
    return 0;
}
