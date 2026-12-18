#include "check.h"
#include "core/util.h"
#include "master/security/logins.h"
#include "net/seal.h"
#include "worker/docker/login.h"

#include <stdlib.h>
#include <string.h>

#define JOURNAL "test_logins.journal"

static void test_seal(void) {
    uint8_t key[AT_SEAL_KEY], other[AT_SEAL_KEY];
    at_buf  a = { 0 }, b = { 0 }, plain = { 0 };
    CHECK(at_seal_make_key(key) && at_seal_make_key(other) && memcmp(key, other, sizeof key) != 0);
    CHECK(at_seal(key, "secret", 6, &a) && at_seal(key, "secret", 6, &b));
    CHECK(a.len == b.len && memcmp(a.data, b.data, a.len) != 0);

    CHECK(at_unseal(key, a.data, a.len, &plain) && plain.len == 6 && !memcmp(plain.data, "secret", 6));
    CHECK(!at_unseal(other, a.data, a.len, &plain));
    CHECK(!at_unseal(key, a.data, 5, &plain));
    for (size_t i = 0; i < a.len; i++) {
        a.data[i] ^= 1;
        CHECK(!at_unseal(key, a.data, a.len, &plain));
        a.data[i] ^= 1;
    }
    at_buf_free(&a);
    at_buf_free(&b);
    at_buf_free(&plain);
}

/* Applies a change to a document. */
static int change(at_stored_document *d, const char *registry, const char *username, const char *password) {
    at_login l   = { registry, username, password, AT_LOGIN_PASSWORD };
    at_buf   out = { 0 };
    int      ok  = at_logins_change(d->data ? d : NULL, &l, &out);
    if (ok) {
        free(d->data);
        d->data = out.data;
        d->len  = out.len;
    }
    return ok;
}

static int has(const at_stored_document *d, const char *registry, const char *username, const char *password) {
    struct yyjson_doc *all = at_logins_open(d);
    at_login           l   = at_logins_find(all, registry);
    int                ok  = !strcmp(l.username, username) && !strcmp(l.password, password) && !strcmp(l.registry, registry);
    at_logins_close(all);
    return ok;
}

static void test_store(void) {
    at_stored_document d = { 0 };
    remove(JOURNAL ".key");
    at_logins_start(JOURNAL);
    CHECK(!at_logins_key() && !change(&d, "ghcr.io", "alice", "secret") && has(NULL, "ghcr.io", "", ""));

    CHECK(at_logins_make_key() && at_logins_key());
    CHECK(change(&d, "ghcr.io", "alice", "secret") && change(&d, "docker.io", "bob", "\"hush\""));
    CHECK(has(&d, "ghcr.io", "alice", "secret") && has(&d, "docker.io", "bob", "\"hush\"") && has(&d, "quay.io", "", ""));
    CHECK(change(&d, "ghcr.io", "alice", "other") && has(&d, "ghcr.io", "alice", "other"));
    CHECK(change(&d, "docker.io", "", "") && has(&d, "docker.io", "", "") && has(&d, "ghcr.io", "alice", "other"));
    for (size_t i = 0; i + 5 < d.len; i++) {
        CHECK(memcmp(d.data + i, "alice", 5) != 0);
    }

    /* Amazon's key is kept as what it is; replaced by a password, it is not. */
    at_login aws = { "1.dkr.ecr.eu-west-1.amazonaws.com", "AKID", "k", AT_LOGIN_AWS };
    at_buf   out = { 0 };
    CHECK(at_logins_change(&d, &aws, &out));
    free(d.data);
    d.data                 = out.data;
    d.len                  = out.len;
    struct yyjson_doc *all = at_logins_open(&d);
    CHECK(at_logins_find(all, aws.registry).kind == AT_LOGIN_AWS && at_logins_find(all, "ghcr.io").kind == AT_LOGIN_PASSWORD);
    at_logins_close(all);
    CHECK(change(&d, aws.registry, "AWS", "p") && has(&d, aws.registry, "AWS", "p"));
    all = at_logins_open(&d);
    CHECK(at_logins_find(all, aws.registry).kind == AT_LOGIN_PASSWORD);
    at_logins_close(all);

    /* The key survives a restart; another one is of no use. */
    at_logins_stop();
    at_logins_start(JOURNAL);
    CHECK(has(&d, "ghcr.io", "alice", "other"));
    uint8_t other[AT_SEAL_KEY] = { 1 };
    CHECK(!at_logins_set_key(other, 5) && at_logins_set_key(other, sizeof other) && has(&d, "ghcr.io", "", ""));
    CHECK(change(&d, "ghcr.io", "alice", "again") && has(&d, "ghcr.io", "alice", "again"));
    at_logins_stop();
    remove(JOURNAL ".key");
    free(d.data);
}

static int comes_from(const char *image, const char *registry) {
    char out[AT_REGISTRY_MAX + 1];
    at_image_registry(image, out);
    return !strcmp(out, registry);
}

static void test_registry(void) {
    CHECK(comes_from("nginx", "docker.io") && comes_from("nginx:1.29", "docker.io") && comes_from("alice/app:1", "docker.io"));
    CHECK(comes_from("docker.io/alice/app", "docker.io") && comes_from("index.docker.io/app", "docker.io"));
    CHECK(comes_from("ghcr.io/alice/app:1", "ghcr.io") && comes_from("localhost/app", "localhost"));
    CHECK(comes_from("127.0.0.1:5000/app", "127.0.0.1:5000") && comes_from("[::1]:5000/app", "[::1]:5000"));
    CHECK(at_registry_valid("ghcr.io") && !at_registry_valid("ghcr") && !at_registry_valid("") && !at_registry_valid("https://ghcr.io"));
}

static void test_docker(void) {
    at_login l    = { "ghcr.io", "al", "x?>", AT_LOGIN_PASSWORD };
    char    *json = at_login_json(&l), *header = at_login_header(&l);
    CHECK(!strcmp(json, "{\"username\":\"al\",\"password\":\"x?>\",\"serveraddress\":\"ghcr.io\"}"));
    CHECK(!strcmp(header, "eyJ1c2VybmFtZSI6ImFsIiwicGFzc3dvcmQiOiJ4Pz4iLCJzZXJ2ZXJhZGRyZXNzIjoiZ2hjci5pbyJ9"));
    free(json);
    free(header);

    l    = (at_login){ "docker.io", "a", "b", AT_LOGIN_PASSWORD };
    json = at_login_json(&l);
    CHECK(strstr(json, "\"https://index.docker.io/v1/\""));
    free(json);
}

int main(void) {
    test_seal();
    test_store();
    test_registry();
    test_docker();
    printf("test_logins ok\n");
    return 0;
}
