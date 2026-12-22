#include "check.h"
#include "master/master.h"
#include "master/security/passwords.h"
#include "net/tls.h"
#include "web/httpc.h"

#include <string.h>
#include <uv.h>

/* The lookup of an address, the public CAs and the connection to Amazon are
 * made up here, as this must work without a network. CMakeLists.txt gives the
 * functions of libraries that this replaces another name. */

#define REGISTRY "1.dkr.ecr.eu-west-1.amazonaws.com"
#define OLD      "{\"authorizationData\": [{\"authorizationToken\": \"QVdTOm9sZA==\"}]}" /* AWS:old */
#define NEW      "{\"authorizationData\": [{\"authorizationToken\": \"QVdTOm5ldw==\"}]}" /* AWS:new */

struct at_httpc {
    const at_httpc_handlers *h;
    void                    *ctx;
    char                     headers[2048];
    int                      closed;
};

static at_net  *net;
static at_httpc conns[4]; /* in the order in which Amazon was asked */
static size_t   nconns;
static char     got[4][16]; /* what each who asked was given; "none" */

at_net *at_master_net(void) {
    return net;
}

at_tls *at_tls_load_public(char *error, size_t size) {
    (void)error;
    (void)size;
    return (at_tls *)(void *)conns; /* only handed on */
}

void at_tls_free(at_tls *t) {
    (void)t;
}

int uv_getaddrinfo(uv_loop_t *loop, uv_getaddrinfo_t *req, uv_getaddrinfo_cb cb, const char *node, const char *service, const struct addrinfo *hints) {
    struct sockaddr_in sa  = { .sin_family = AF_INET };
    struct addrinfo    res = { .ai_family = AF_INET, .ai_addr = (struct sockaddr *)&sa };
    (void)loop;
    (void)service;
    (void)hints;
    CHECK(strcmp(node, "ecr.eu-west-1.amazonaws.com") == 0);
    cb(req, 0, &res);
    return 0;
}

void uv_freeaddrinfo(struct addrinfo *res) {
    (void)res;
}

at_httpc *at_httpc_open_to(uv_loop_t *loop, const char *addr, const char *name, at_tls *tls, const at_httpc_handlers *h, void *ctx) {
    (void)loop;
    (void)addr;
    (void)name;
    (void)tls;
    CHECK(nconns < 4);
    at_httpc *c = &conns[nconns++];
    c->h        = h;
    c->ctx      = ctx;
    return c;
}

void at_httpc_send_as(at_httpc *c, const char *method, const char *path, const char *type, const char *headers, const void *body, size_t len) {
    (void)method;
    (void)path;
    (void)type;
    (void)body;
    (void)len;
    snprintf(c->headers, sizeof c->headers, "%s", headers);
}

void at_httpc_close(at_httpc *c) {
    c->closed = 1;
}

/* Amazon answers. */
static void answer(at_httpc *c, const char *text) {
    CHECK(!c->closed);
    c->h->on_head(c, 200, NULL, c->ctx);
    c->h->on_body(c, text, strlen(text), c->ctx);
    c->h->on_end(c, c->ctx);
}

static void on_done(const at_login *login, const char *why, void *ctx) {
    CHECK(login || (why && *why));
    snprintf(ctx, sizeof got[0], "%s", login ? login->password : "none");
}

/* Asking may fail before Amazon is asked at all, also the first time: here as
 * the registry is not one of Amazon's. */
static void test_cannot_ask(void) {
    at_login key = { "registry.example.com", "AKIDEXAMPLE", "secret", AT_LOGIN_AWS };
    at_passwords_get(&key, on_done, got[0]);
    CHECK(strcmp(got[0], "none") == 0 && nconns == 0);
    at_passwords_get(&key, on_done, got[1]);
    CHECK(strcmp(got[1], "none") == 0 && nconns == 0);
}

/* A key that is replaced while Amazon is asked with it: each key gets its own
 * password, whichever comes first. */
static void test_key_replaced(void) {
    at_login before = { REGISTRY, "AKIDOLD", "secret", AT_LOGIN_AWS }, after = { REGISTRY, "AKIDNEW", "secret", AT_LOGIN_AWS };
    memset(got, 0, sizeof got);
    at_passwords_get(&before, on_done, got[0]);
    at_passwords_get(&after, on_done, got[1]);
    at_passwords_get(&after, on_done, got[2]); /* waits with the one before it */
    CHECK(nconns == 2 && strstr(conns[0].headers, "AKIDOLD") && strstr(conns[1].headers, "AKIDNEW"));

    answer(&conns[0], OLD);
    CHECK(strcmp(got[0], "old") == 0 && !*got[1] && !*got[2]);
    answer(&conns[1], NEW);
    CHECK(strcmp(got[1], "new") == 0 && strcmp(got[2], "new") == 0);

    /* It is kept. */
    at_passwords_get(&after, on_done, got[3]);
    CHECK(strcmp(got[3], "new") == 0 && nconns == 2);
}

int main(void) {
    net = at_net_create(NULL);
    CHECK(net);
    test_cannot_ask();
    test_key_replaced();

    at_passwords_stop();
    at_net_destroy(net);
    at_passwords_free();
    puts("test_passwords ok");
    return 0;
}
