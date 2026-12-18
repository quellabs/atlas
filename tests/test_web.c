/* The web page: changes to services, the cluster as it shows it, and the web
 * server. */
#include "check.h"
#include "services/edit.h"
#include "services/spec.h"
#include "web/cluster.h"
#include "web/http.h"

#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define PORT    17480
#define ADDRESS "127.0.0.1:17480"

/* ---- changes to services ---- */

/* What a check of atlas deploy finds, and what it says. */
typedef int deploy_check(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len);

static int says(deploy_check *check, const char *deployed, const char *fresh, char said[2048]) {
    FILE *f = tmpfile();
    CHECK(f);
    int found = check(f, deployed, strlen(deployed), fresh, strlen(fresh));
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    size_t n = fread(said, 1, 2047, f);
    said[n]  = 0;
    fclose(f);
    return found;
}

static int undoes(const char *deployed, const char *fresh, char said[2048]) {
    return says(at_edit_undone, deployed, fresh, said);
}

static int removes(const char *deployed, const char *fresh, char said[2048]) {
    return says(at_edit_removed, deployed, fresh, said);
}

/* atlas deploy is told when a file would undo what was changed on the page,
 * which marks what it writes with its first line, as page.js does. */
static void test_undone(void) {
    static const char text[] = "{ // mine\n \"services\": { \"a\": { \"image\": \"x\" }, \"b\": { \"image\": \"y\", }, } }";
    static const char one[]  = "// Changed on the Atlas page at 2001-09-09 01:46:40 UTC. Keep this line: atlas deploy looks at it.\n"
                               "{\"services\": {\"a\": {\"image\": \"x\", \"count\": 3}, \"b\": {\"image\": \"y\"}}}";
    static const char two[]  = "// Changed on the Atlas page at 2001-09-09 01:46:41 UTC. Keep this line: atlas deploy looks at it.\n"
                               "{\"services\": {\"a\": {\"image\": \"x\", \"count\": 3}}}";
    char              said[2048];

    CHECK(undoes(one, text, said) && strstr(said, "a: \"count\" is 3 now, and missing in the file") && !strstr(said, "  b"));
    CHECK(undoes(two, text, said) && strstr(said, "b: it is only in the file"));
    CHECK(undoes(one, "{\"services\":{}}", said) && strstr(said, "b: it is not in the file"));
    CHECK(!undoes(text, "{\"services\":{}}", said) && !*said);
    CHECK(!undoes(one, "{\"services\":{\"b\":{\"image\":\"y\"},\"a\":{\"count\":3,\"image\":\"x\"}}}", said));

    /* Not if it was made from what the page has made. */
    char mine[1024];
    snprintf(mine, sizeof mine, "%.*s\r\n{\"services\":{}}", (int)strcspn(one, "\n"), one);
    CHECK(!undoes(one, mine, said));
}

/* atlas deploy is told when a file leaves out services that are deployed,
 * so that it removes them only with --prune. */
static void test_removed(void) {
    static const char web[]  = "{ \"services\": { \"web\": { \"image\": \"nginx:1.29\", \"count\": 2 } } }";
    static const char both[] = "{ // and another\n \"services\": { \"web\": { \"image\": \"nginx:1.30\" }, \"other\": { \"image\": \"x\", }, } }";
    char              said[2048];

    /* Leaving one out removes it: each is named. */
    CHECK(removes(web, "{\"services\": {\"another_web\": {\"image\": \"x\"}}}", said));
    CHECK(strcmp(said, "These services are deployed but not in the file, so they would be removed:\n  web\n") == 0);
    CHECK(removes(both, "{\"services\": {}}", said) && strstr(said, "  web\n") && strstr(said, "  other\n"));

    /* Adding and changing services removes none. */
    CHECK(!removes(web, both, said) && !*said);
    CHECK(!removes(both, "{\"services\": {\"other\": {\"image\": \"y\"}, \"web\": {\"image\": \"z\"}, \"new\": {\"image\": \"n\"}}}", said) && !*said);

    /* Without services deployed now there is nothing to remove. */
    CHECK(!removes("{\"services\": {}}", web, said) && !*said);
    CHECK(!removes("not json", web, said) && !*said);

    /* It can only count them, too. */
    CHECK(at_edit_removed(NULL, both, strlen(both), web, strlen(web)));
}

/* A restart is a change to the description: it gives the copies another
 * hash, and so replaces them. */
static void test_restarted(void) {
    static const char plain[] = "{\"services\": {\"a\": {\"image\": \"x\"}}}";
    static const char once[]  = "{\"services\": {\"a\": {\"image\": \"x\", \"restarted\": \"2026-12-16T10:00:00Z\"}}}";
    static const char again[] = "{\"services\": {\"a\": {\"image\": \"x\", \"restarted\": \"2026-12-16T11:00:00Z\"}}}";
    at_services       a, b, c, bad;
    char              error[256];
    CHECK(at_services_parse(&a, plain, sizeof plain - 1, error, sizeof error));
    CHECK(at_services_parse(&b, once, sizeof once - 1, error, sizeof error));
    CHECK(at_services_parse(&c, again, sizeof again - 1, error, sizeof error));
    CHECK(strcmp(a.items[0].hash, b.items[0].hash) != 0 && strcmp(b.items[0].hash, c.items[0].hash) != 0);
    CHECK(!a.items[0].restarted && strcmp(b.items[0].restarted, "2026-12-16T10:00:00Z") == 0);
    static const char wrong[] = "{\"services\": {\"a\": {\"image\": \"x\", \"restarted\": 1}}}";
    CHECK(!at_services_parse(&bad, wrong, sizeof wrong - 1, error, sizeof error) && strstr(error, "restarted"));
    at_services_free(&a);
    at_services_free(&b);
    at_services_free(&c);
}

/* Tells a view of a task, as the master would. */
static void got_task(at_view *v, const char *owner, const char *id, uint8_t state, uint8_t stopping) {
    at_resources   r      = { 500, 1 << 26 };
    at_task_status status = {
        { owner, id },
        state,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
    at_task_info info = { 1, status, "web", "node-1", "nginx", r, stopping, NULL, 0, 0, 0 };
    at_buf       b    = { 0 };
    CHECK(at_encode_task_info(&b, &info) == AT_OK);
    at_frame f = { AT_MSG_TASK, 0, 0, b.data, b.len };
    CHECK(at_view_got_task(v, &f));
    at_buf_free(&b);
}

/* What the masters' page for admins shows: the cluster, with every task that
 * the masters have, of whichever manager; and nothing of services. */
static void test_cluster_state(void) {
    at_view      view = { 0 };
    at_resources r    = { 4000, 1 << 30 };
    at_node_info node = { 1, "node-1", AT_NODE_UP, "linux", "amd64", r, r, NULL, 0, NULL, 0, "10.0.0.1", NULL, 0 };
    at_buf       b    = { 0 };
    CHECK(at_encode_node_info(&b, &node) == AT_OK);
    at_frame f = { AT_MSG_NODE, 0, 0, b.data, b.len };
    CHECK(at_view_got_node(&view, &f));
    at_buf_free(&b);

    got_task(&view, "services", "web.1", AT_TASK_RUNNING, 0);
    got_task(&view, "batch", "job-1", AT_TASK_RUNNING, 1);
    got_task(&view, "cli", "x-1", AT_TASK_EXITED, 0);

    size_t      len;
    char       *json = at_web_cluster_json("c", &view, NULL, &len);
    yyjson_doc *doc  = yyjson_read(json, len, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "cluster")), "c") == 0);
    CHECK(!yyjson_obj_get(root, "services") && !yyjson_obj_get(root, "others") && !yyjson_obj_get(root, "description"));
    CHECK(yyjson_arr_size(yyjson_obj_get(root, "tasks")) == 3); /* the one that has ended too, for the page to filter */
    CHECK(yyjson_get_bool(yyjson_ptr_get(root, "/tasks/2/ended")) && yyjson_arr_size(yyjson_ptr_get(root, "/tasks/0/ports")) == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/tasks/1/owner")), "batch") == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/tasks/1/state")), "stopping") == 0);
    CHECK(strcmp(yyjson_get_str(yyjson_ptr_get(root, "/tasks/0/group")), "web") == 0); /* as its manager chose it */
    CHECK(yyjson_get_uint(yyjson_ptr_get(root, "/nodes/0/tasks")) == 2 && yyjson_arr_size(yyjson_obj_get(root, "managers")) == 0);
    yyjson_doc_free(doc);
    free(json);
    at_view_clear(&view);
}

/* A request that changes something must come from the page itself. */
static void test_from_page(void) {
    at_http_request r = { 0 };
    snprintf(r.host, sizeof r.host, "m1:7401");
    CHECK(!at_http_from_page(&r, 1)); /* without X-Atlas */
    snprintf(r.mark, sizeof r.mark, "1");
    CHECK(at_http_from_page(&r, 1));
    snprintf(r.origin, sizeof r.origin, "https://m1:7401");
    CHECK(at_http_from_page(&r, 1) && !at_http_from_page(&r, 0));
    snprintf(r.origin, sizeof r.origin, "https://evil.example");
    CHECK(!at_http_from_page(&r, 1));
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
    char body[8192];
    requests++;
    if (hold) {
        held = r;
        return;
    }
    snprintf(body, sizeof body, "%s %s host=%s mark=%s admin=%s len=%zu from=%s|", r->method, r->url, r->host, r->mark, r->admin, r->len, r->from);
    if (strcmp(r->url, "/stream") == 0) {
        snprintf(body, sizeof body, "stream=%d|", at_http_can_stream(r));
    }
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
    CHECK(strstr(say("GET /a HTTP/1.1\r\nHost: h\r\nX-Atlas: 1\r\n\r\n", "|"), "GET /a host=h mark=1 admin= len=0 from=127.0.0.1|"));
    CHECK(strncmp(got, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(got, "X-More: 1\r\n") && strstr(got, "X-Frame-Options: DENY"));

    /* Again on the same connection, and in pieces. */
    say("PO", NULL);
    say("ST /b?", NULL);
    say("c HTTP/1.1\r\nHo", NULL);
    say("st: so", NULL);
    say("me\r\nContent-Length: 5\r\n\r\nab", NULL);
    CHECK(ngot == 0);
    CHECK(strstr(say("cde", "|"), "POST /b?c host=some mark= admin= len=5 "));
    CHECK(strstr(say("GET /c HTTP/1.1\r\nAtlas-Admin: 3082\r\n\r\n", "|"), "GET /c host= mark= admin=3082 "));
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

/* HTTP/1.0 is answered as any other; only a stream needs HTTP/1.1. */
static void test_old_http(void) {
    dial();
    CHECK(strstr(say("GET /a HTTP/1.0\r\nHost: h\r\n\r\n", "|"), "GET /a host=h "));
    CHECK(strncmp(got, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(got, "Connection: close\r\n"));
    go();
    CHECK(closed);
    hang_up();

    dial();
    CHECK(strstr(say("GET /stream HTTP/1.0\r\n\r\n", "|"), "stream=0|"));
    hang_up();
    dial();
    CHECK(strstr(say("GET /stream HTTP/1.1\r\n\r\n", "|"), "stream=1|"));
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
    test_undone();
    test_removed();
    test_restarted();
    test_cluster_state();
    test_from_page();

    uv_loop_init(&loop);
    uv_timer_init(&loop, &limit);
    server = at_http_start(&loop, ADDRESS, NULL, &h);
    CHECK(server);
    test_http();
    test_old_http();
    test_bad_http();
    test_late();
    uv_close((uv_handle_t *)&limit, NULL);
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(uv_loop_close(&loop) == 0);
    printf("ok\n");
    return 0;
}
