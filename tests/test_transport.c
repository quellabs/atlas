#include "atlas/net.h"
#include "check.h"

#include <string.h>
#include <uv.h>

#define ADDR "127.0.0.1:17400"
#define MSG  0x0100

/* Each test gets its own network with both ends on one loop. */
static struct {
    at_net  *net;
    at_conn *client, *server;
    int      opens, closes;
    int      client_reason, server_reason; /* -1 until closed */
    size_t   sizes[16];
    int      nsizes, received;
    uint8_t *payload;
    int      in_call;
} t;

static uv_timer_t timer;
static int        secure;   /* run the tests over TLS */
#define CLIENT ((void *)&t) /* ctx for the dialing side; the server's is NULL */

static void on_close(at_conn *c, int reason, void *ctx) {
    (void)c;
    CHECK(!t.in_call); /* never called from inside at_send or at_close */
    t.closes++;
    int *slot = ctx ? &t.client_reason : &t.server_reason;
    CHECK(*slot == -1); /* exactly once */
    *slot = reason;
    if (ctx) {
        t.client = NULL;
    } else {
        t.server = NULL;
    }
}

static void server_open(at_conn *c, void *ctx) {
    (void)ctx;
    t.opens++;
    t.server = c;
}

static void client_open(at_conn *c, void *ctx) {
    (void)ctx;
    t.opens++;
    t.client = c;
}

static void setup(const at_net_options *o) {
    memset(&t, 0, sizeof t);
    t.client_reason = t.server_reason = -1;
    at_net_options options            = o ? *o : at_net_defaults();
    if (secure) {
        char error[256];
        options.tls = at_tls_load("transport-cert", error, sizeof error);
        CHECK(options.tls);
    }
    t.net = at_net_create(&options);
    CHECK(t.net);
    uv_timer_init(at_net_loop(t.net), &timer);
}

static void teardown(void) {
    uv_close((uv_handle_t *)&timer, NULL);
    at_net_destroy(t.net);
}

static void connect_pair(const char *addr, const at_handlers *s, const at_handlers *c) {
    CHECK(at_listen(t.net, addr, s, NULL) == AT_OK);
    CHECK(at_dial(t.net, addr, c, CLIENT) == AT_OK);
}

static void stop_cb(uv_timer_t *x) {
    (void)x;
    at_net_stop(t.net);
}

/* Checks that inspect open connections run here, before shutdown. */
static int closes_before_stop;

static void end_cb(uv_timer_t *x) {
    closes_before_stop = t.closes;
    stop_cb(x);
}

static void run_for(uint64_t ms) {
    uv_timer_start(&timer, end_cb, ms, 0);
    at_net_run(t.net);
}

/* -- echo: every payload size survives a round trip -- */

static void echo(at_conn *c, const at_frame *f, void *ctx) {
    (void)ctx;
    CHECK(at_send(c, f->type, f->request_id, f->data, f->len) == AT_OK);
}

static void echo_open(at_conn *c, void *ctx) {
    client_open(c, ctx);
    for (int i = 0; i < t.nsizes; i++) {
        CHECK(at_send(c, MSG, (uint64_t)i, t.payload, t.sizes[i]) == AT_OK);
    }
    CHECK(at_send(c, MSG, 0, t.payload, AT_FRAME_MAX_PAYLOAD + 1) == AT_ERR_INVALID);
    CHECK(at_send(c, AT_FRAME_PING, 0, NULL, 0) == AT_ERR_INVALID);
}

static void echo_reply(at_conn *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)ctx;
    CHECK(f->request_id == (uint64_t)t.received);
    CHECK(f->len == t.sizes[t.received]);
    CHECK(memcmp(f->data, t.payload, f->len) == 0);
    if (++t.received == t.nsizes) {
        at_net_stop(t.net);
    }
}

static void test_echo(const char *addr) {
    setup(NULL);
    const size_t sizes[] = { 0, 1, 100, 65536, 65537, 500000, AT_FRAME_MAX_PAYLOAD, 5 };
    t.nsizes             = (int)(sizeof sizes / sizeof *sizes);
    memcpy(t.sizes, sizes, sizeof sizes);
    t.payload = malloc(AT_FRAME_MAX_PAYLOAD);
    CHECK(t.payload);
    for (size_t i = 0; i < AT_FRAME_MAX_PAYLOAD; i++) {
        t.payload[i] = (uint8_t)(i * 31 >> 3);
    }
    at_handlers s = { server_open, echo, on_close }, c = { echo_open, echo_reply, on_close };
    connect_pair(addr, &s, &c);
    run_for(20000);
    CHECK(t.received == t.nsizes);
    teardown();
    CHECK(t.closes == 2 && t.client_reason == AT_CLOSE_SHUTDOWN);
    free(t.payload);
}

/* -- closing inside on_frame: later frames in the same read are dropped -- */

static void close_on_frame(at_conn *c, const at_frame *f, void *ctx) {
    (void)f;
    (void)ctx;
    t.received++;
    t.in_call = 1;
    at_close(c);
    at_close(c);
    t.in_call = 0;
    CHECK(at_send(c, MSG, 0, NULL, 0) == AT_ERR_NOT_OPEN);
}

static void send_three(at_conn *c, void *ctx) {
    client_open(c, ctx);
    for (int i = 0; i < 3; i++) {
        CHECK(at_send(c, MSG, 0, "x", 1) == AT_OK);
    }
}

static void test_close_in_callback(void) {
    setup(NULL);
    at_handlers s = { server_open, close_on_frame, on_close }, c = { send_three, NULL, on_close };
    connect_pair(ADDR, &s, &c);
    run_for(500);
    CHECK(t.received == 1 && t.server_reason == AT_CLOSE_LOCAL);
    CHECK(t.client_reason == AT_CLOSE_PEER || t.client_reason == AT_CLOSE_ERROR);
    teardown();
    CHECK(t.closes == 2);
}

/* -- failed dials -- */

static void test_dial_errors(void) {
    at_net_options o = { 0, 5000, 1 << 20, NULL };
    setup(&o);
    at_handlers c     = { client_open, NULL, on_close };
    const char *bad[] = { "", "127.0.0.1", "127.0.0.1:", "127.0.0.1:70000", "127.0.0.1:1x", "host:80", "[::1:80" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(at_dial(t.net, bad[i], &c, CLIENT) == AT_ERR_INVALID);
    }
    CHECK(at_dial(t.net, "127.0.0.1:17499", &c, CLIENT) == AT_OK);
    run_for(4000);
    CHECK(t.opens == 0 && t.closes == 1 && t.client_reason == AT_CLOSE_CONNECT_FAILED);
    teardown();
}

/* -- slow peer: bounded memory, then closed -- */

static void slow_open(at_conn *c, void *ctx) {
    client_open(c, ctx);
    at_pause(c);
}

static void flood(uv_timer_t *x) {
    static uint8_t block[65536];
    for (int i = 0; i < 16 && t.server; i++) {
        t.in_call = 1;
        int r     = at_send(t.server, MSG, 0, block, sizeof block);
        t.in_call = 0;
        if (r == AT_ERR_SLOW) {
            uv_timer_start(x, stop_cb, 200, 0);
            return;
        }
        CHECK(r == AT_OK);
    }
}

static void test_slow_peer(void) {
    at_net_options o = { 0, 0, 1 << 20, NULL };
    setup(&o);
    at_handlers s = { server_open, NULL, on_close }, c = { slow_open, NULL, on_close };
    connect_pair(ADDR, &s, &c);
    uv_timer_start(&timer, flood, 50, 5);
    at_net_run(t.net);
    CHECK(t.server_reason == AT_CLOSE_SLOW);
    teardown();
    CHECK(t.closes == 2);
}

/* -- keepalive: pinging peers live, silent peers die -- */

static void test_keepalive(void) {
    at_handlers    s = { server_open, NULL, on_close }, c = { client_open, NULL, on_close };
    at_net_options o = { 50, 200, 1 << 20, NULL };
    setup(&o);
    connect_pair(ADDR, &s, &c);
    run_for(1000);
    CHECK(t.opens == 2 && closes_before_stop == 0);
    teardown();

    o.ping_ms = 0;
    setup(&o);
    connect_pair(ADDR, &s, &c);
    run_for(1000);
    CHECK(t.opens == 2 && closes_before_stop == 2);
    CHECK(t.server_reason == AT_CLOSE_TIMEOUT || t.client_reason == AT_CLOSE_TIMEOUT);
    teardown();
}

/* -- a stall in our own loop must not time out healthy peers -- */

static void stall(uv_timer_t *x) {
    uv_sleep(600);
    uv_timer_start(x, end_cb, 1000, 0);
}

static void test_stall(void) {
    at_net_options o = { 50, 200, 1 << 20, NULL };
    setup(&o);
    at_handlers s = { server_open, NULL, on_close }, c = { client_open, NULL, on_close };
    connect_pair(ADDR, &s, &c);
    uv_timer_start(&timer, stall, 100, 0);
    at_net_run(t.net);
    CHECK(t.opens == 2 && closes_before_stop == 0);
    teardown();
}

/* -- garbage from something that is not Atlas -- */

static uv_tcp_t     raw;
static uv_connect_t raw_connect;
static uv_write_t   raw_write;

static void raw_connected(uv_connect_t *r, int status) {
    CHECK(status == 0);
    static char junk[] = "GET / HTTP/1.1\r\nHost: atlas\r\n\r\n";
    uv_buf_t    b      = uv_buf_init(junk, sizeof junk - 1);
    CHECK(uv_write(&raw_write, r->handle, &b, 1, NULL) == 0);
}

static void test_garbage(void) {
    setup(NULL);
    at_handlers s = { server_open, echo, on_close };
    CHECK(at_listen(t.net, ADDR, &s, NULL) == AT_OK);
    struct sockaddr_in sa;
    uv_ip4_addr("127.0.0.1", 17400, &sa);
    uv_tcp_init(at_net_loop(t.net), &raw);
    uv_tcp_connect(&raw_connect, &raw, (const struct sockaddr *)&sa, raw_connected);
    run_for(500);
    CHECK(t.server_reason == (secure ? -1 : AT_CLOSE_PROTOCOL));
    CHECK(t.opens == !secure); /* with TLS, the application never sees it */
    uv_close((uv_handle_t *)&raw, NULL);
    teardown();
}

static void test_backoff(void) {
    at_backoff b = AT_BACKOFF_INIT;
    for (uint32_t i = 0; i < 100; i++) {
        uint32_t cap = b.cap_ms;
        CHECK(at_backoff_next(&b, 0xffffffffu - i * 7919u) <= cap);
        CHECK(b.cap_ms <= 30000);
    }
    CHECK(b.cap_ms == 30000);
}

static int have_ipv6(void) {
    uv_interface_address_t *ifs;
    int                     n, found = 0;
    if (uv_interface_addresses(&ifs, &n) != 0) {
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (ifs[i].is_internal && ifs[i].address.address4.sin_family == AF_INET6) {
            found = 1;
        }
    }
    uv_free_interface_addresses(ifs, n);
    return found;
}

/* -- without certificates, only this machine -- */

static void test_addresses(void) {
    static const char *const local[] = { "127.0.0.1:17498", "127.1.2.3:17498", "[::1]:17498" };
    static const char *const other[] = { "0.0.0.0:17498", "10.0.0.1:17498", "128.0.0.1:17498", "[::]:17498", "[fe80::1]:17498" };
    at_handlers              h       = { NULL, NULL, NULL };
    setup(NULL);
    for (size_t i = 0; i < 3; i++) {
        CHECK(at_addr_allowed(t.net, local[i]));
    }
    for (size_t i = 0; i < 5; i++) {
        CHECK(at_addr_valid(other[i]) && at_addr_allowed(t.net, other[i]) == secure);
        if (!secure) {
            CHECK(at_listen(t.net, other[i], &h, NULL) == AT_ERR_INSECURE);
            CHECK(at_dial(t.net, other[i], &h, NULL) == AT_ERR_INSECURE);
        }
    }
    CHECK(!at_addr_allowed(t.net, "nonsense"));
    teardown();
}

/* -- where a server says that it is reached, given where it listens -- */

static void test_advertised(void) {
    CHECK(at_addr_anywhere("0.0.0.0:7401") && at_addr_anywhere("[::]:7401"));
    CHECK(!at_addr_anywhere("127.0.0.1:7401") && !at_addr_anywhere("10.0.0.1:7401") && !at_addr_anywhere("nonsense"));

    /* Where it listens is enough, unless that is everywhere. */
    CHECK(!at_addr_advertised("127.0.0.1:7401", NULL) && !at_addr_advertised("10.0.0.1:7401", NULL));
    CHECK(at_addr_advertised("0.0.0.0:7401", NULL) && at_addr_advertised("[::]:7401", NULL));
    CHECK(at_addr_advertised("nonsense", NULL) && at_addr_advertised("nonsense", "10.0.0.1:7401"));

    /* Another address or port is fine, as behind NAT; nobody connects to
     * "everywhere", and only this machine reaches one that listens here. */
    CHECK(!at_addr_advertised("0.0.0.0:7401", "10.0.0.1:7401") && !at_addr_advertised("[::]:7401", "[fe80::1]:7401"));
    CHECK(!at_addr_advertised("10.0.0.1:7401", "192.0.2.1:17401") && !at_addr_advertised("127.0.0.1:7401", "127.0.0.2:7401"));
    CHECK(at_addr_advertised("0.0.0.0:7401", "0.0.0.0:7401") && at_addr_advertised("0.0.0.0:7401", "nonsense"));
    CHECK(at_addr_advertised("127.0.0.1:7401", "10.0.0.1:7401") && at_addr_advertised("[::1]:7401", "10.0.0.1:7401"));
}

static void remove_certificates(void) {
    static const char *const files[] = { "transport-ca/ca.pem", "transport-ca/ca-key.pem", "transport-cert/ca.pem", "transport-cert/cert.pem", "transport-cert/key.pem" };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        remove(files[i]);
    }
}

static void test_all(void) {
    test_echo(ADDR);
    if (have_ipv6()) {
        test_echo("[::1]:17400");
    } else {
        puts("no IPv6 loopback; skipped");
    }
    test_close_in_callback();
    test_dial_errors();
    test_slow_peer();
    test_keepalive();
    test_stall();
    test_garbage();
    test_addresses();
    test_advertised();
}

int main(void) {
    char error[256];
    test_all();
    test_backoff();

    /* A master's certificate can be used at both ends. */
    remove_certificates();
    CHECK(at_cert_create_ca("transport-ca", "test", error, sizeof error));
    CHECK(at_cert_issue("transport-ca", "master", "m1", "transport-cert", 1, error, sizeof error));
    secure = 1;
    test_all();
    remove_certificates();
    puts("test_transport ok");
    return 0;
}
