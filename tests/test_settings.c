#include "check.h"
#include "cli/settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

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

    /* Nothing is current before atlas cluster. */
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

/* Reads settings that should be refused, and says whether the error has a
 * text in it. */
static int refused(const char *text, const char *words) {
    at_settings s;
    char        error[512] = "";
    int         ok         = at_settings_parse(&s, text, strlen(text), error, sizeof error);
    if (ok) {
        at_settings_free(&s);
    }
    return !ok && strstr(error, words);
}

static void test_clouds(void) {
    at_settings s;
    char        cwd[1024], text[2048];
    size_t      size = sizeof cwd;
    FILE       *f    = fopen("test_settings_key.json", "wb");
    CHECK(f && fputs("{\"type\": \"service_account\"}\n", f) >= 0 && fclose(f) == 0 && uv_cwd(cwd, &size) == 0);

    /* Google's key file is the password; Azure's service principal is a
     * username and password; Amazon's key goes to the masters as it is. */
    snprintf(text, sizeof text, "{\"registries\": {\"europe-docker.pkg.dev\": {\"google\": \"%s/test_settings_key.json\"}, \"a.azurecr.io\": {\"azure\": {\"client_id\": \"id\", \"client_secret\": \"s\"}}, \"1.dkr.ecr.eu-west-1.amazonaws.com\": {\"aws\": {\"access_key\": \"AKID\", \"secret_key\": \"k\"}}}}", cwd);
    for (char *p = text; *p; p++) {
        *p = *p == '\\' ? '/' : *p; /* JSON takes no backslash of Windows */
    }
    CHECK(parse(&s, text) && s.nlogins == 3 && !*s.logins[0].password);                                  /* the file is read when it is needed */
    CHECK(at_settings_read_keys(&s, text, sizeof text) && at_settings_read_keys(&s, text, sizeof text)); /* not twice */
    CHECK(!strcmp(s.logins[0].username, "_json_key") && !strcmp(s.logins[0].password, "{\"type\": \"service_account\"}\n") && s.logins[0].kind == AT_LOGIN_PASSWORD);
    CHECK(!strcmp(s.logins[1].username, "id") && !strcmp(s.logins[1].password, "s") && s.logins[1].kind == AT_LOGIN_PASSWORD);
    CHECK(!strcmp(s.logins[2].username, "AKID") && !strcmp(s.logins[2].password, "k") && s.logins[2].kind == AT_LOGIN_AWS);
    at_settings_free(&s);
    remove("test_settings_key.json");

    /* Only what needs the key file misses it. */
    char error[512] = "";
    CHECK(parse(&s, "{\"registries\": {\"x.pkg.dev\": {\"google\": \"/there/is/no/such.json\"}}}"));
    CHECK(!at_settings_read_keys(&s, error, sizeof error) && !strcmp(error, "x.pkg.dev: cannot read Google's key file /there/is/no/such.json"));
    at_settings_free(&s);

    CHECK(refused("{\"registries\": {\"ghcr.io\": {\"aws\": {\"access_key\": \"a\", \"secret_key\": \"b\"}}}}", "ACCOUNT.dkr.ecr.REGION.amazonaws.com"));
    CHECK(refused("{\"registries\": {\"a.azurecr.io\": {\"azure\": {\"client_id\": \"a\"}}}}", "\"google\", \"azure\" or \"aws\""));
    CHECK(refused("{\"registries\": {\"a.azurecr.io\": {\"azure\": {\"client_id\": \"a\", \"client_secret\": \"b\"}, \"username\": \"c\"}}}", "and nothing else"));
    CHECK(refused("{\"registries\": {\"x.pkg.dev\": {\"google\": 1}}}", "\"google\", \"azure\" or \"aws\""));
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
    test_clouds();
    test_invalid();
    test_path();
    printf("test_settings ok\n");
    return 0;
}
