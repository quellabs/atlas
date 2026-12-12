#include "check.h"
#include "cli/settings.h"

#include <stdlib.h>
#include <string.h>

static int parse(at_settings *s, const char *text) {
    char error[256] = "";
    int  ok         = at_settings_parse(s, text, strlen(text), error, sizeof error);
    CHECK(ok == !*error);
    return ok;
}

static void test_valid(void) {
    at_settings s;
    CHECK(parse(&s, "\xef\xbb\xbf{ // comment\n\"current\": \"prod\", \"clusters\": {\"prod\": {\"masters\": [\"a:1\", \"b:2\",], \"ca\": \"/ca-prod\"}, \"staging\": {\"masters\": []},},}"));
    CHECK(s.nclusters == 2 && !strcmp(s.current, "prod"));

    const at_known_cluster *k = at_settings_current(&s);
    CHECK(k && !strcmp(k->name, "prod") && k->nmasters == 2 && !strcmp(k->masters[1], "b:2"));
    CHECK(!strcmp(k->ca, "/ca-prod"));
    k = at_settings_find(&s, "staging");
    CHECK(k && !k->nmasters && !k->ca);
    CHECK(!at_settings_find(&s, "test"));
    at_settings_free(&s);

    /* Nothing is current before atlas connect. */
    CHECK(parse(&s, "{\"clusters\": {\"prod\": {\"ca\": \"/ca-prod\"}}}") && !at_settings_current(&s));
    at_settings_free(&s);
    CHECK(parse(&s, "{}") && !s.nclusters);
    at_settings_free(&s);
}

static void test_add(void) {
    at_settings s;
    CHECK(parse(&s, "{\"clusters\": {\"prod\": {\"masters\": [\"a:1\"]}}}"));
    CHECK(at_settings_add(&s, "prod") == at_settings_find(&s, "prod")); /* not twice */

    const at_known_cluster *k = at_settings_add(&s, "staging");
    CHECK(s.nclusters == 2 && !strcmp(k->name, "staging") && !k->nmasters && !k->ca);
    s.current = k->name;
    CHECK(at_settings_current(&s) == k);
    at_settings_free(&s);
}

static void test_registries(void) {
    at_settings s;
    char        error[256];
    CHECK(parse(&s, "{\"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": \"x\"}, \"docker.io\": false}}"));
    CHECK(s.nlogins == 2 && !strcmp(s.logins[0].registry, "ghcr.io") && !strcmp(s.logins[0].username, "alice") && !strcmp(s.logins[0].password, "x"));
    CHECK(!strcmp(s.logins[1].registry, "docker.io") && !*s.logins[1].username);
    at_settings_free(&s);

    const char *text = "{\"registries\": {\"https://ghcr.io\": false}}";
    CHECK(!at_settings_parse(&s, text, strlen(text), error, sizeof error) && strstr(error, "such as ghcr.io"));
}

static void test_invalid(void) {
    static const char *const files[] = {
        "",
        "{",
        "[]",
        "{\"masters\": [\"a:1\"]}",
        "{\"current\": \"prod\"}",
        "{\"current\": 1, \"clusters\": {\"prod\": {}}}",
        "{\"clusters\": []}",
        "{\"clusters\": {\"Prod\": {}}}",
        "{\"clusters\": {\"prod\": []}}",
        "{\"clusters\": {\"prod\": {\"masters\": \"a:1\"}}}",
        "{\"clusters\": {\"prod\": {\"masters\": [1]}}}",
        "{\"clusters\": {\"prod\": {\"masters\": [\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"10\"]}}}",
        "{\"clusters\": {\"prod\": {\"tls\": \"\"}}}",
        "{\"clusters\": {\"prod\": {\"ca\": 1}}}",
        "{\"clusters\": {\"prod\": {\"x\": 1}}}",
        "{\"x\": 1}",
        "{\"registries\": false}",
        "{\"registries\": {\"ghcr.io\": true}}",
        "{\"registries\": {\"ghcr.io\": {\"username\": \"alice\"}}}",
        "{\"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": 1}}}",
        "{\"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": \"x\", \"email\": \"y\"}}}",
    };
    at_settings s;
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        CHECK(!parse(&s, files[i]));
    }
}

static void test_path(void) {
    char *path = at_settings_path("alice");
    CHECK(strstr(path, "/.atlas/alice"));
    free(path);
    path = at_settings_path("/etc/alice");
    CHECK(!strcmp(path, "/etc/alice"));
    free(path);
    path = at_settings_path("C:\\alice");
    CHECK(!strcmp(path, "C:\\alice"));
    free(path);
}

int main(void) {
    test_valid();
    test_add();
    test_registries();
    test_invalid();
    test_path();
    printf("test_settings ok\n");
    return 0;
}
