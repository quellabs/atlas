#include "check.h"
#include "core/util.h"
#include "names/access.h"
#include "names/names.h"
#include "names/server.h"

#include <string.h>

#define PORT   17453
#define SERVER 17454

/* ---- questions ---- */

/* Writes a question; returns its length. */
static size_t ask(uint8_t *out, const char *name, uint16_t type) {
    static const uint8_t head[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
    memcpy(out, head, sizeof head);
    size_t n = sizeof head;
    while (*name) {
        size_t len = strcspn(name, ".");
        out[n++]   = (uint8_t)len;
        memcpy(out + n, name, len);
        n += len;
        name += len + (name[len] == '.');
    }
    out[n++] = 0;
    out[n++] = (uint8_t)(type >> 8);
    out[n++] = (uint8_t)type;
    out[n++] = 0;
    out[n++] = 1;
    return n;
}

static void test_dns(void) {
    uint8_t         packet[512], out[AT_DNS_ANSWER];
    at_dns_question q;
    size_t          len = ask(packet, "Db.services.ATLAS", AT_DNS_A);
    CHECK(at_dns_read(packet, len, &q) && strcmp(q.name, "db.services.atlas") == 0 && q.type == 1 && q.end == len);

    /* Half of one, or something else, is not read. */
    for (size_t i = 0; i < len; i++) {
        CHECK(!at_dns_read(packet, i, &q));
    }
    packet[2] |= 0x80;
    CHECK(!at_dns_read(packet, len, &q));
    packet[2] = 1;
    packet[5] = 2;
    CHECK(!at_dns_read(packet, len, &q));
    packet[5]  = 1;
    packet[12] = 0xc0; /* a reference */
    CHECK(!at_dns_read(packet, len, &q));

    /* One can put a dot or a zero inside a part of a name. */
    len = ask(packet, "ab.cd.atlas", AT_DNS_A);
    CHECK(packet[13] == 'a');
    packet[13] = '.';
    packet[14] = 0;
    CHECK(at_dns_read(packet, len, &q) && strcmp(q.name, "?"
                                                         "?.cd.atlas")
                                              == 0);

    len                 = ask(packet, "db.services.atlas", AT_DNS_A);
    const at_ipv4 ips[] = { { { 10, 0, 0, 1 } }, { { 10, 0, 0, 2 } } };
    CHECK(at_dns_read(packet, len, &q));
    size_t n = at_dns_answer(out, packet, &q, AT_DNS_OK, 5, ips, 2);
    CHECK(n == len + 32 && out[0] == 0x12 && out[2] == 0x85 && out[3] == 0x80 && out[7] == 2);
    CHECK(out[len] == 0xc0 && out[len + 1] == 12 && out[len + 9] == 5 && memcmp(out + len + 12, ips[0].bytes, 4) == 0 && memcmp(out + n - 4, ips[1].bytes, 4) == 0);
    CHECK(at_dns_answer(out, packet, &q, AT_DNS_UNKNOWN, 0, NULL, 0) == len && out[3] == 0x83);
    CHECK(at_dns_room(&q) >= 25);
}

/* ---- names ---- */

static at_names names;

static void node(const char *id, uint8_t status, const char *address) {
    at_resources r    = { 1000, 1 << 30 };
    at_node_info info = { 1, id, status, "linux", "amd64", r, r, NULL, 0, NULL, 0, address };
    at_buf       b    = { 0 };
    CHECK(at_encode_node_info(&b, &info) == AT_OK);
    at_frame f = { AT_MSG_NODE, 0, 0, b.data, b.len };
    CHECK(at_names_got_node(&names, &f));
    at_buf_free(&b);
}

static at_port ports[] = {
    { 5432, 5432, AT_TCP, 0 },
    { 1,    1,    AT_TCP, 1 }
};
static at_task_status state = {
    { "services", "" },
    AT_TASK_RUNNING,
    0,
    "",
    AT_HEALTH_UNCHECKED
};

static void task(const char *id, const char *group, const char *on, uint8_t stopping, uint32_t port, uint32_t nports) {
    at_resources r      = { 100, 1 << 26 };
    at_task_info info   = { 1, state, group, on, "x", r, stopping, ports + port, nports, 0, 0 };
    at_buf       b      = { 0 };
    info.status.task.id = id;
    CHECK(at_encode_task_info(&b, &info) == AT_OK);
    at_frame f = { AT_MSG_TASK, 0, 0, b.data, b.len };
    CHECK(at_names_got_task(&names, &f));
    at_buf_free(&b);
}

static at_ipv4 found[25];

/* Returns the last byte of the only address, or 100 + how many there are. */
static int where(const char *name) {
    size_t n = at_names_find(&names, name, found, 25);
    return n == 1 ? found[0].bytes[3] : 100 + (int)n;
}

static void test_names(void) {
    CHECK(at_names_ours("atlas") && at_names_ours("x.atlas") && !at_names_ours("xatlas") && !at_names_ours("atlas.com") && !at_names_ours(""));

    node("n1", AT_NODE_UP, "10.0.0.1");
    node("n2", AT_NODE_UP, "10.0.0.2");
    node("n3", AT_NODE_UP, "");
    const char *db = "db.services.atlas";
    CHECK(!at_names_known(&names, db) && at_names_known(&names, "services.atlas"));
    task("a", "db", "n1", 0, 0, 1);
    CHECK(at_names_known(&names, db) && where(db) == 1 && !at_names_known(&names, "x.db.services.atlas"));

    /* Each machine once, and only if its address is known. */
    task("b", "db", "n1", 0, 0, 1);
    CHECK(where(db) == 1);
    task("c", "db", "n3", 0, 0, 1);
    CHECK(where(db) == 1);
    task("d", "db", "n2", 0, 0, 2);
    CHECK(where(db) == 102 && at_names_find(&names, db, found, 1) == 1);

    /* Not one that is stopping, or cannot be reached. */
    task("d", "db", "n2", 1, 0, 1);
    CHECK(where(db) == 1);
    task("d", "db", "n2", 0, 1, 1);
    CHECK(where(db) == 1);
    task("d", "db", "n2", 0, 0, 0);
    CHECK(where(db) == 1);

    /* Nor one that does not work, or not yet. */
    state.health = AT_HEALTH_BAD;
    task("d", "db", "n2", 0, 0, 1);
    CHECK(where(db) == 1);
    state.health = AT_HEALTH_UNKNOWN;
    task("d", "db", "n2", 0, 0, 1);
    CHECK(where(db) == 1);
    state.health = AT_HEALTH_GOOD;
    task("d", "db", "n2", 0, 0, 1);
    CHECK(where(db) == 102);

    /* A machine that is not connected only counts if there is no other. */
    node("n1", AT_NODE_DOWN, "10.0.0.1");
    CHECK(where(db) == 2);
    node("n2", AT_NODE_DOWN, "10.0.0.2");
    CHECK(where(db) == 102);
    node("n2", AT_NODE_LOST, "10.0.0.2");
    CHECK(where(db) == 1);

    /* What has ended leaves only its name. */
    state.state = AT_TASK_EXITED;
    task("a", "db", "n1", 0, 0, 1);
    task("b", "db", "n1", 0, 0, 1);
    task("c", "db", "n3", 0, 0, 1);
    task("d", "db", "n2", 0, 0, 1);
    CHECK(where(db) == 100 && at_names_known(&names, db) && names.view.ntasks == 0);

    /* A dot would make it ambiguous. */
    state.state = AT_TASK_RUNNING;
    task("e", "db.x", "n1", 0, 0, 1);
    task("f", "", "n1", 0, 0, 1);
    CHECK(names.view.ntasks == 0 && !at_names_known(&names, "db.x.services.atlas") && names.nseen == 1);

    CHECK(at_names_has_node(&names, (const uint8_t[]){ 10, 0, 0, 2 }) && !at_names_has_node(&names, (const uint8_t[]){ 10, 0, 0, 3 }));
    at_names_clear(&names);
}

static void test_access(void) {
    const uint8_t own[] = { 10, 0, 1, 5 }, mask[] = { 255, 255, 255, 0 }, all[] = { 0, 0, 0, 0 };
    CHECK(at_access_near((const uint8_t[]){ 10, 0, 1, 9 }, own, mask) && !at_access_near((const uint8_t[]){ 10, 0, 2, 9 }, own, mask));
    CHECK(!at_access_near((const uint8_t[]){ 8, 8, 8, 8 }, own, all) && at_access_near((const uint8_t[]){ 192, 168, 0, 1 }, own, all));
    CHECK(at_access_private((const uint8_t[]){ 172, 31, 0, 1 }) && !at_access_private((const uint8_t[]){ 172, 32, 0, 1 }) && !at_access_private((const uint8_t[]){ 100, 128, 0, 1 }));
    at_access_refresh();
    CHECK(at_access_local((const uint8_t[]){ 127, 0, 0, 1 }) && !at_access_local((const uint8_t[]){ 8, 8, 8, 8 }));
}

/* ---- the server ---- */

static uv_loop_t          loop;
static struct sockaddr_in here, upstream;
static int                may = 1;
static int                upstream_asked, upstream_silent, upstream_lies;
static uint8_t            got[4096];
static size_t             got_len;

static void on_room(uv_handle_t *h, size_t size, uv_buf_t *buf) {
    (void)h;
    (void)size;
    static char room[4096];
    *buf = uv_buf_init(room, sizeof room);
}

static int allowed(const uint8_t ip[4]) {
    return may && ip[0] == 127;
}

static size_t answer(uint8_t out[AT_DNS_ANSWER], const uint8_t *packet, const at_dns_question *q) {
    return at_names_ours(q->name) ? at_dns_answer(out, packet, q, AT_DNS_UNKNOWN, 0, NULL, 0) : 0;
}

/* The server that questions are passed on to. Its answer is the question, with
 * a byte that says that it is an answer. */
static void on_upstream(uv_udp_t *h, ssize_t nread, const uv_buf_t *buf, const struct sockaddr *from, unsigned flags) {
    (void)flags;
    if (nread <= 0 || !from) {
        return;
    }
    upstream_asked++;
    if (upstream_silent) {
        return;
    }
    buf->base[2] = (char)0x81;
    uv_buf_t b   = uv_buf_init(buf->base, (unsigned)nread);
    if (upstream_lies) { /* as someone who guesses */
        buf->base[0] ^= 1;
        uv_udp_try_send(h, &b, 1, from);
        buf->base[0] ^= 1;
        buf->base[13] ^= 1;
    }
    uv_udp_try_send(h, &b, 1, from);
}

static void on_got(uv_udp_t *h, ssize_t nread, const uv_buf_t *buf, const struct sockaddr *from, unsigned flags) {
    (void)h;
    (void)flags;
    if (nread > 0 && from) {
        memcpy(got, buf->base, (size_t)nread);
        got_len = (size_t)nread;
    }
}

static void run(int ms) {
    uint64_t end = uv_hrtime() + (uint64_t)ms * 1000000;
    while (!got_len && uv_hrtime() < end) {
        uv_run(&loop, UV_RUN_NOWAIT);
        uv_sleep(1);
    }
}

static int lookup(const char *name, int ms) {
    uv_udp_t *socket = malloc(sizeof *socket);
    uint8_t   packet[512];
    size_t    len = ask(packet, name, AT_DNS_A);
    uv_buf_t  b   = uv_buf_init((char *)packet, (unsigned)len);
    got_len       = 0;
    uv_udp_init(&loop, socket);
    CHECK(uv_udp_try_send(socket, &b, 1, (const struct sockaddr *)&here) == (int)len);
    uv_udp_recv_start(socket, on_room, on_got);
    run(ms);
    uv_close((uv_handle_t *)socket, (uv_close_cb)free);
    uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(!got_len || (got_len == len && memcmp(got, packet, 2) == 0));
    return got_len ? got[3] & 15 : -1;
}

static void on_tcp_read(uv_stream_t *h, ssize_t nread, const uv_buf_t *buf) {
    (void)h;
    if (nread > 0) {
        memcpy(got, buf->base, (size_t)nread);
        got_len = (size_t)nread;
    }
}

static void on_tcp(uv_connect_t *req, int status) {
    static uint8_t    packet[514];
    static uv_write_t write;
    CHECK(status == 0);
    size_t len = ask(packet + 2, "x.y.atlas", AT_DNS_A);
    packet[1]  = (uint8_t)len;
    uv_buf_t b = uv_buf_init((char *)packet, (unsigned)len + 2);
    uv_read_start(req->handle, on_room, on_tcp_read);
    uv_write(&write, req->handle, &b, 1, NULL);
}

static void test_server(void) {
    uv_udp_t up;
    uv_tcp_t tcp;
    uv_loop_init(&loop);
    uv_ip4_addr("127.0.0.1", PORT, &here);
    uv_ip4_addr("127.0.0.1", SERVER, &upstream);
    uv_udp_init(&loop, &up);
    CHECK(uv_udp_bind(&up, (const struct sockaddr *)&upstream, 0) == 0);
    uv_udp_recv_start(&up, on_room, on_upstream);
    at_dns_host h = { &loop, here, { upstream }, 1, allowed, answer };
    CHECK(at_dns_start(&h) == 0);

    /* Our own names are never passed on. */
    CHECK(lookup("db.services.atlas", 2000) == AT_DNS_UNKNOWN && upstream_asked == 0);
    CHECK(lookup("example.com", 2000) == 0 && upstream_asked == 1 && got[2] == 0x81);

    /* Who may not ask gets no answer. */
    may = 0;
    CHECK(lookup("db.services.atlas", 300) == -1 && lookup("example.com", 300) == -1 && upstream_asked == 1);
    may = 1;

    /* An answer to something else does not count, nor does none at all. */
    upstream_lies = 1;
    CHECK(lookup("example.com", 4000) == AT_DNS_FAILED && upstream_asked > 3);
    upstream_lies   = 0;
    upstream_silent = 1;
    CHECK(lookup("example.com", 4000) == AT_DNS_FAILED);

    /* By TCP. */
    uv_connect_t connect;
    got_len = 0;
    uv_tcp_init(&loop, &tcp);
    CHECK(uv_tcp_connect(&connect, &tcp, (const struct sockaddr *)&here, on_tcp) == 0);
    run(2000);
    CHECK(got_len > 14 && got[1] == got_len - 2 && got[2] == 0x12 && (got[5] & 15) == AT_DNS_UNKNOWN);

    /* It can be stopped while it is busy. */
    CHECK(lookup("example.com", 100) == -1);
    uv_close((uv_handle_t *)&tcp, NULL);
    uv_close((uv_handle_t *)&up, NULL);
    at_dns_stop();
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(uv_loop_close(&loop) == 0);
}

int main(void) {
    test_dns();
    test_names();
    test_access();
    test_server();
    printf("test_names ok\n");
    return 0;
}
