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
    CHECK(parse(&s, "\xef\xbb\xbf{ // comment\n\"masters\": [\"a:1\", \"b:2\",], \"tls\": \"alice\", \"cluster\": \"x\"}"));
    CHECK(s.nmasters == 2 && !strcmp(s.masters[1], "b:2") && !strcmp(s.tls, "alice") && !strcmp(s.cluster, "x"));
    at_settings_free(&s);

    CHECK(parse(&s, "{\"masters\": [\"a:1\"]}") && !s.tls && !s.cluster);
    at_settings_free(&s);
}

static void test_registries(void) {
    at_settings s;
    char        error[256];
    CHECK(parse(&s, "{\"masters\": [\"a:1\"], \"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": \"x\"}, \"docker.io\": false}}"));
    CHECK(s.nlogins == 2 && !strcmp(s.logins[0].registry, "ghcr.io") && !strcmp(s.logins[0].username, "alice") && !strcmp(s.logins[0].password, "x"));
    CHECK(!strcmp(s.logins[1].registry, "docker.io") && !*s.logins[1].username);
    at_settings_free(&s);

    const char *text = "{\"masters\": [\"a:1\"], \"registries\": {\"https://ghcr.io\": false}}";
    CHECK(!at_settings_parse(&s, text, strlen(text), error, sizeof error) && strstr(error, "such as ghcr.io"));
}

static void test_invalid(void) {
    static const char *const files[] = {
        "",
        "{",
        "[]",
        "{}",
        "{\"masters\": []}",
        "{\"masters\": \"a:1\"}",
        "{\"masters\": [1]}",
        "{\"masters\": [\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"10\"]}",
        "{\"masters\": [\"a:1\"], \"tls\": \"\"}",
        "{\"masters\": [\"a:1\"], \"cluster\": 1}",
        "{\"masters\": [\"a:1\"], \"x\": 1}",
        "{\"masters\": [\"a:1\"], \"registries\": false}",
        "{\"masters\": [\"a:1\"], \"registries\": {\"ghcr.io\": true}}",
        "{\"masters\": [\"a:1\"], \"registries\": {\"ghcr.io\": {\"username\": \"alice\"}}}",
        "{\"masters\": [\"a:1\"], \"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": 1}}}",
        "{\"masters\": [\"a:1\"], \"registries\": {\"ghcr.io\": {\"username\": \"alice\", \"password\": \"x\", \"email\": \"y\"}}}",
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
    test_registries();
    test_invalid();
    test_path();
    printf("test_settings ok\n");
    return 0;
}
