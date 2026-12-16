/* The web page: passwords, changes to services, and the web server. */
#include "check.h"
#include "net/password.h"
#include "services/edit.h"
#include "services/spec.h"
#include "web/http.h"
#include "web/lock.h"
#include "web/state.h"

#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define PORT    17480
#define ADDRESS "127.0.0.1:17480"

/* ---- passwords ---- */

static void test_password(void) {
    char a[AT_PASSWORD_HASH], b[AT_PASSWORD_HASH];
    CHECK(at_password_hash("some password", a) && at_password_hash("some password", b));
    CHECK(strcmp(a, b) != 0 && !strstr(a, "some"));
    CHECK(at_password_check(a, "some password") && at_password_check(b, "some password"));
    CHECK(!at_password_check(a, "some passwore") && !at_password_check(a, ""));
    CHECK(!at_password_check("", "") && !at_password_check("pbkdf2-sha256 1 00 00", ""));

    /* Computed with Python's hashlib.pbkdf2_hmac. */
    CHECK(at_password_check("pbkdf2-sha256 1000 000102030405060708090a0b0c0d0e0f 08ee985160e6ba139d01348ccec56c28519d9810f62042500465109026a72e27", "known password"));
}

static void test_lock(void) {
    char hash[AT_PASSWORD_HASH], token[AT_TOKEN_LEN + 1], other[AT_TOKEN_LEN + 1];
    CHECK(!at_lock_is_set() && at_lock_open("a", "", 0, token) == AT_LOCK_NONE);
    CHECK(!at_lock_check("", 0));
    CHECK(at_password_hash("right password", hash));
    at_lock_set(hash, strlen(hash));

    /* Those who log in get in, until they log out, or stay away. */
    CHECK(at_lock_is_set() && at_lock_open("a", "right password", 0, token) == AT_LOCK_OPENED);
    CHECK(strlen(token) == AT_TOKEN_LEN && at_lock_check(token, 1));
    CHECK(at_lock_open("a", "right password", 0, other) == AT_LOCK_OPENED && strcmp(token, other) != 0);
    at_lock_close(other);
    CHECK(!at_lock_check(other, 1) && at_lock_check(token, 1));
    CHECK(at_lock_check(token, AT_LOGIN_LASTS) && at_lock_check(token, AT_LOGIN_LASTS * 2 - 1));
    CHECK(!at_lock_check(token, AT_LOGIN_LASTS * 3));
    CHECK(!at_lock_check("0000000000000000000000000000000000000000000000000000000000000000", 0));

    /* The same password again changes nothing; another one logs all out. */
    CHECK(at_lock_open("a", "right password", 0, token) == AT_LOCK_OPENED);
    at_lock_set(hash, strlen(hash));
    CHECK(at_lock_check(token, 1));
    CHECK(at_password_hash("another password", hash));
    at_lock_set(hash, strlen(hash));
    CHECK(!at_lock_check(token, 1));
}

static void test_guessing(void) {
    char     token[AT_TOKEN_LEN + 1];
    uint64_t now = 100000;
    for (int i = 0; i < 4; i++) {
        CHECK(at_lock_open("b", "wrong", now, token) == AT_LOCK_WRONG);
    }

    /* Now one has to wait, even with the right one; but not elsewhere. */
    CHECK(at_lock_open("b", "another password", now, token) == AT_LOCK_WAIT);
    CHECK(at_lock_open("c", "another password", now, token) == AT_LOCK_OPENED);
    CHECK(at_lock_open("b", "wrong", now + 1000, token) == AT_LOCK_WRONG);
    CHECK(at_lock_open("b", "another password", now + 2000, token) == AT_LOCK_WAIT);
    CHECK(at_lock_open("b", "another password", now + 3000, token) == AT_LOCK_OPENED);
    CHECK(at_lock_open("b", "wrong", now + 3000, token) == AT_LOCK_WRONG);
    CHECK(at_lock_open("b", "another password", now + 3000, token) == AT_LOCK_OPENED);

    /* From many addresses, it is slow too. */
    int  tried = 0;
    char who[16];
    for (int i = 0; i < 100; i++) {
        snprintf(who, sizeof who, "x%d", i);
        tried += at_lock_open(who, "wrong", now + 60000, token) == AT_LOCK_WRONG;
    }
    CHECK(tried == 10);
}

/* ---- changes to services ---- */

static char *edit(const char *text, const char *name, const char *service, char error[256]) {
    size_t      len = 0;
    yyjson_doc *doc = service ? yyjson_read(service, strlen(service), 0) : NULL;
    char       *out = at_edit_service(text, text ? strlen(text) : 0, name, yyjson_doc_get_root(doc), 1000000000, &len, error, 256);
    CHECK(!out || strlen(out) == len);
    yyjson_doc_free(doc);
    return out;
}

static int undoes(const char *deployed, const char *fresh, char said[2048]) {
    FILE *f = tmpfile();
    CHECK(f);
    int undone = at_edit_undone(f, deployed, strlen(deployed), fresh, strlen(fresh));
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    size_t n = fread(said, 1, 2047, f);
    said[n]  = 0;
    fclose(f);
    return undone;
}

static void test_edit(void) {
    static const char text[]     = "{ // mine\n \"services\": { \"a\": { \"image\": \"x\" }, \"b\": { \"image\": \"y\", }, } }";
    char              error[256] = "", said[2048];

    char *one = edit(text, "a", "{\"image\":\"x\",\"count\":3}", error);
    CHECK(one && strncmp(one, "// Changed on the Atlas page at 2001-09-09 01:46:40 UTC.", 56) == 0);
    CHECK(strstr(one, "\"count\": 3") && strstr(one, "\"y\"") && strstr(one, "\"a\"") < strstr(one, "\"b\""));
    char *two = edit(one, "b", NULL, error);
    CHECK(two && !strstr(two, "\"b\"") && strstr(two, "\"a\""));
    char *three = edit(NULL, "new", "{\"image\":\"z\"}", error);
    CHECK(three && strstr(three, "\"new\""));

    /* What would not be valid. */
    CHECK(!edit(text, "a", "{}", error) && strstr(error, "image"));
    CHECK(!edit(text, "a", "{\"image\":\"x\",\"nonsense\":1}", error) && strstr(error, "nonsense"));
    CHECK(!edit(text, "not a name", "{\"image\":\"x\"}", error));
    CHECK(!edit("nonsense", "a", "{\"image\":\"x\"}", error));
    CHECK(!edit("{}", "a", "{\"image\":\"x\"}", error));

    /* Whoever deploys a file is told if it would undo that. */
    CHECK(undoes(one, text, said) && strstr(said, "a: \"count\" is 3 now, and missing in the file") && !strstr(said, "  b"));
    CHECK(undoes(two, text, said) && strstr(said, "b: it is only in the file"));
    CHECK(undoes(one, "{\"services\":{}}", said) && strstr(said, "b: it is not in the file"));
    CHECK(!undoes(text, "{\"services\":{}}", said) && !*said);
    CHECK(!undoes(one, "{\"services\":{\"b\":{\"image\":\"y\"},\"a\":{\"count\":3,\"image\":\"x\"}}}", said));

    /* Not if it was made from what the page has made. */
    char mine[1024];
    snprintf(mine, sizeof mine, "%.*s\r\n{\"services\":{}}", (int)strcspn(one, "\n"), one);
    CHECK(!undoes(one, mine, said));
    free(one);
    free(two);
    free(three);
}

static void test_state(void) {
    static const char text[] = "{ \"services\": { \"a\": { \"image\": \"<b>\" } } }";
    char              error[256], x[17], y[17];
    size_t            len;
    at_view           view = { 0 };
    at_services       services;
    CHECK(at_services_parse(&services, text, sizeof text - 1, error, sizeof error));

    /* A manager that the master says is away; then that it is connected. */
    at_buf            b       = { 0 };
    at_manager_status manager = { "names", AT_MANAGER_AWAY };
    for (int i = 0; i < 2; i++, manager.status = AT_MANAGER_CONNECTED) {
        b.len = 0;
        CHECK(at_encode_manager_status(&b, &manager) == AT_OK);
        at_frame f = { AT_MSG_MANAGER_STATUS, 0, 0, b.data, b.len };
        CHECK(at_view_got_manager(&view, &f));
    }
    at_buf_free(&b);
    CHECK(view.nmanagers == 1);

    at_web_state s    = { "c", "services", &view, &services, text, sizeof text - 1, 1, NULL };
    char        *json = at_web_state_json(&s, &len);
    yyjson_doc  *doc  = yyjson_read(json, len, 0);
    yyjson_val  *root = yyjson_doc_get_root(doc);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/services/0/image")), "<b>") == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/description/a/image")), "<b>") == 0);
    CHECK(yyjson_get_uint(yyjson_ptr_get(root, "/services/0/count")) == 1);
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "id")), "services") == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/managers/0/id")), "names") == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/managers/0/status")), "connected") == 0);
    at_web_base(text, sizeof text - 1, x);
    at_web_base(text, sizeof text - 2, y);
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "base")), x) == 0 && strcmp(x, y) != 0);
    yyjson_doc_free(doc);
    free(json);
    at_services_free(&services);
    at_view_clear(&view);
}

/* ---- the web server ---- */

static uv_loop_t        loop;
static uv_timer_t       limit;
static at_http         *server;
static uv_tcp_t         client;
static uv_connect_t     connecting;
static uv_write_t       writing;
static at_http_request *held;
static int              requests, gone, hold, closed;
static char             got[2 * 1024 * 1024];
static size_t           ngot;
static const char      *until; /* stop when this has arrived */

static void on_request(at_http_request *r) {
    char body[1400];
    requests++;
    if (hold) {
        held = r;
        return;
    }
    snprintf(body, sizeof body, "%s %s host=%s mark=%s len=%zu from=%s|", r->method, r->url, r->host, r->mark, r->len, r->from);
    at_http_answer(r, 200, "text/plain", "X-More: 1\r\n", body, strlen(body));
}

static void on_gone(at_http_request *r) {
    CHECK(r == held);
    held = NULL;
    gone++;
    uv_stop(&loop);
}

static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    (void)h;
    (void)size;
    *buf = uv_buf_init(got + ngot, (unsigned)(sizeof got - ngot - 1));
}

static void on_read(uv_stream_t *s, ssize_t n, const uv_buf_t *buf) {
    (void)buf;
    if (n < 0) {
        closed = 1;
        uv_read_stop(s);
        uv_stop(&loop);
        return;
    }
    ngot += (size_t)n;
    got[ngot] = '\0';
    if (until && strstr(got, until)) {
        uv_stop(&loop);
    }
}

static void on_connect(uv_connect_t *c, int status) {
    CHECK(status == 0);
    uv_read_start(c->handle, on_room, on_read);
    uv_stop(&loop);
}

static void on_limit(uv_timer_t *timer) {
    (void)timer;
    uv_stop(&loop);
}

static void go(void) {
    uv_run(&loop, UV_RUN_DEFAULT);
}

static void dial(void) {
    struct sockaddr_in sa;
    ngot = closed = 0;
    got[0]        = '\0';
    uv_ip4_addr("127.0.0.1", PORT, &sa);
    uv_tcp_init(&loop, &client);
    CHECK(uv_tcp_connect(&connecting, &client, (const struct sockaddr *)&sa, on_connect) == 0);
    go();
}

static void hang_up(void) {
    uv_close((uv_handle_t *)&client, NULL);
    for (int i = 0; i < 20; i++) {
        uv_run(&loop, UV_RUN_NOWAIT);
    }
}

/* Sends something, and waits for an answer, or for the end. */
static const char *say(const char *text, const char *want) {
    uv_buf_t b = uv_buf_init((char *)(uintptr_t)text, (unsigned)strlen(text));
    ngot       = 0;
    got[0]     = '\0';
    until      = want;
    CHECK(uv_write(&writing, (uv_stream_t *)&client, &b, 1, NULL) == 0);
    uv_timer_start(&limit, on_limit, want ? 3000 : 100, 0);
    go();
    return got;
}

static void test_http(void) {
    dial();
    CHECK(strstr(say("GET /a HTTP/1.1\r\nHost: h\r\nX-Atlas: 1\r\n\r\n", "|"), "GET /a host=h mark=1 len=0 from=127.0.0.1|"));
    CHECK(strncmp(got, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(got, "X-More: 1\r\n") && strstr(got, "X-Frame-Options: DENY"));

    /* Again on the same connection, and in pieces. */
    say("PO", NULL);
    say("ST /b?", NULL);
    say("c HTTP/1.1\r\nHo", NULL);
    say("st: so", NULL);
    say("me\r\nContent-Length: 5\r\n\r\nab", NULL);
    CHECK(ngot == 0);
    CHECK(strstr(say("cde", "|"), "POST /b?c host=some mark= len=5 "));
    CHECK(strstr(say("GET / HTTP/1.1\r\nConnection: close\r\n\r\n", "|"), "Connection: close"));
    go();
    CHECK(closed);
    hang_up();
}

static void refused(const char *text) {
    dial();
    int before = requests;
    say(text, "|");
    CHECK(closed && requests == before);
    hang_up();
}

static void test_bad_http(void) {
    static char big[600000];
    refused("nonsense\r\n\r\n");
    refused("GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n");
    refused("POST / HTTP/1.1\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n");

    /* Too much of something. */
    memset(big, 'a', 3000);
    memcpy(big, "GET /", 5);
    strcpy(big + 3000, " HTTP/1.1\r\n\r\n");
    refused(big);
    memset(big, 'a', 40000);
    memcpy(big, "GET / HTTP/1.1\r\nX-B: ", 21);
    strcpy(big + 40000, "\r\n\r\n");
    refused(big);
    memset(big, 'a', sizeof big - 1);
    memcpy(big, "POST / HTTP/1.1\r\nContent-Length: 599000\r\n\r\n", 43);
    refused(big);

    /* Two at once. */
    refused("GET / HTTP/1.1\r\n\r\nGET / HTTP/1.1\r\n\r\n");
}

static void test_late(void) {
    dial();
    hold = 1;
    say("GET /late HTTP/1.1\r\n\r\n", NULL);
    CHECK(held && ngot == 0);
    at_http_answer(held, 404, "text/plain", "", "late|", 5);
    held  = NULL;
    until = "late|";
    uv_timer_start(&limit, on_limit, 3000, 0);
    go();
    CHECK(strstr(got, "404 Not Found"));

    /* Nobody waits for it any more. */
    say("GET /late HTTP/1.1\r\n\r\n", NULL);
    CHECK(held);
    uv_close((uv_handle_t *)&client, NULL);
    uv_timer_start(&limit, on_limit, 3000, 0);
    go();
    CHECK(gone == 1);

    /* Nor does it survive the server. */
    dial();
    say("GET /late HTTP/1.1\r\n\r\n", NULL);
    CHECK(held);
    at_http_stop(server);
    CHECK(gone == 2);
    hold = 0;
    hang_up();
}

int main(void) {
    const at_http_handlers h = { on_request, on_gone, 1 };
    test_password();
    test_lock();
    test_guessing();
    test_edit();
    test_state();

    uv_loop_init(&loop);
    uv_timer_init(&loop, &limit);
    server = at_http_start(&loop, ADDRESS, NULL, &h);
    CHECK(server);
    test_http();
    test_bad_http();
    test_late();
    uv_close((uv_handle_t *)&limit, NULL);
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(uv_loop_close(&loop) == 0);
    printf("ok\n");
    return 0;
}
