/* Load test for the transport.
 *   netload server ADDR SECONDS
 *   netload healthy|slow|dead|churn ADDR SECONDS COUNT
 * healthy  connect, stay idle, reconnect with backoff
 * slow     ask to be flooded, then stop reading
 * dead     connect and never send anything
 * churn    connect and disconnect continuously
 */
#include "atlas/net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define FLOOD_ME 0x0100
#define FLOOD    0x0101

static at_net    *net;
static uv_timer_t end_timer;

static uint32_t rnd(void) {
    uint32_t r = 0;
    uv_random(NULL, NULL, &r, sizeof r, 0, NULL);
    return r;
}

static void on_end(uv_timer_t *x) {
    (void)x;
    at_net_stop(net);
}

static void print_reasons(const long *counts) {
    for (int i = 0; i < AT_CLOSE_REASONS; i++) {
        if (counts[i]) {
            printf(" %s=%ld", at_close_reason_name(i), counts[i]);
        }
    }
    printf("\n");
    fflush(stdout);
}

/* ---- server ---- */

typedef struct flooded {
    at_conn        *c;
    struct flooded *next;
} flooded;

static flooded   *floods;
static uv_timer_t stats_timer, flood_timer;
static long       conns, accepted, reasons[AT_CLOSE_REASONS];
static double     last_cpu;
static uint64_t   last_time, start_time;

static double cpu_seconds(void) {
    uv_rusage_t u;
    uv_getrusage(&u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static void srv_open(at_conn *c, void *ctx) {
    (void)c;
    (void)ctx;
    conns++;
    accepted++;
}

static void srv_frame(at_conn *c, const at_frame *f, void *ctx) {
    (void)ctx;
    if (f->type != FLOOD_ME || at_conn_data(c)) {
        return;
    }
    flooded *e = malloc(sizeof *e);
    if (!e) {
        abort();
    }
    e->c    = c;
    e->next = floods;
    floods  = e;
    at_conn_set_data(c, e);
}

static void srv_close(at_conn *c, int reason, void *ctx) {
    (void)ctx;
    conns--;
    reasons[reason]++;
    flooded *e = at_conn_data(c);
    if (!e) {
        return;
    }
    flooded **p = &floods;
    while (*p != e) {
        p = &(*p)->next;
    }
    *p = e->next;
    free(e);
}

static void on_flood(uv_timer_t *x) {
    (void)x;
    static char block[65536];
    for (flooded *e = floods; e; e = e->next) {
        at_send(e->c, FLOOD, 0, block, sizeof block);
    }
}

static void on_stats(uv_timer_t *x) {
    (void)x;
    uint64_t now = uv_hrtime();
    double   cpu = cpu_seconds();
    size_t   rss = 0;
    uv_resident_set_memory(&rss);
    printf("t=%.0f conns=%ld cpu=%.2f rss_mb=%.1f accepted=%ld",
           (double)(now - start_time) / 1e9, conns,
           100.0 * (cpu - last_cpu) / ((double)(now - last_time) / 1e9),
           (double)rss / 1048576.0, accepted);
    print_reasons(reasons);
    last_cpu  = cpu;
    last_time = now;
}

static int run_server(const char *addr, uint64_t ms) {
    net = at_net_create(NULL);
    if (!net) {
        return 1;
    }
    at_handlers h = { srv_open, srv_frame, srv_close };
    if (at_listen(net, addr, &h, NULL) != AT_OK) {
        fprintf(stderr, "cannot listen on %s\n", addr);
        at_net_destroy(net);
        return 1;
    }
    uv_loop_t *loop = at_net_loop(net);
    start_time = last_time = uv_hrtime();
    last_cpu               = cpu_seconds();
    uv_timer_init(loop, &stats_timer);
    uv_timer_init(loop, &flood_timer);
    uv_timer_init(loop, &end_timer);
    uv_timer_start(&stats_timer, on_stats, 1000, 1000);
    uv_timer_start(&flood_timer, on_flood, 20, 20);
    uv_timer_start(&end_timer, on_end, ms, 0);
    at_net_run(net);
    uv_close((uv_handle_t *)&stats_timer, NULL);
    uv_close((uv_handle_t *)&flood_timer, NULL);
    uv_close((uv_handle_t *)&end_timer, NULL);
    at_net_destroy(net);
    return 0;
}

/* ---- workers ---- */

enum mode {
    HEALTHY,
    SLOW,
    DEAD,
    CHURN,
    MODES
};

static const char *const mode_names[MODES] = { "healthy", "slow", "dead", "churn" };

typedef struct {
    at_conn   *c;
    uv_timer_t timer;
    at_backoff backoff;
} worker;

static int         mode;
static const char *worker_addr;
static long        opens;

static void on_worker_timer(uv_timer_t *timer);

static void schedule(worker *a, uint32_t ms) {
    uv_timer_start(&a->timer, on_worker_timer, ms, 0);
}

static void ag_open(at_conn *c, void *ctx) {
    worker *a = ctx;
    a->c      = c;
    opens++;
    a->backoff = (at_backoff)AT_BACKOFF_INIT;
    if (mode == SLOW) {
        at_send(c, FLOOD_ME, 0, NULL, 0);
        at_pause(c);
    } else if (mode == CHURN) {
        schedule(a, rnd() % 2000);
    }
}

static void ag_close(at_conn *c, int reason, void *ctx) {
    (void)c;
    worker *a = ctx;
    a->c      = NULL;
    reasons[reason]++;
    if (!uv_is_closing((uv_handle_t *)&a->timer)) {
        schedule(a, at_backoff_next(&a->backoff, rnd()));
    }
}

static void on_worker_timer(uv_timer_t *timer) {
    static const at_handlers h = { ag_open, NULL, ag_close };
    worker                  *a = timer->data;
    if (a->c) {
        at_close(a->c); /* churn */
    } else if (at_dial(net, worker_addr, &h, a) != AT_OK) {
        schedule(a, at_backoff_next(&a->backoff, rnd()));
    }
}

static int run_workers(const char *addr, uint64_t ms, int count) {
    at_net_options o = at_net_defaults();
    if (mode == DEAD) {
        o.ping_ms = o.timeout_ms = 0;
    }
    worker_addr     = addr;
    worker *workers = calloc((size_t)count, sizeof *workers);
    if (!workers) {
        return 1;
    }
    net = at_net_create(&o);
    if (!net) {
        free(workers);
        return 1;
    }
    uv_loop_t *loop = at_net_loop(net);
    for (int i = 0; i < count; i++) {
        workers[i].backoff = (at_backoff)AT_BACKOFF_INIT;
        uv_timer_init(loop, &workers[i].timer);
        workers[i].timer.data = &workers[i];
        schedule(&workers[i], rnd() % 2000);
    }
    uv_timer_init(loop, &end_timer);
    uv_timer_start(&end_timer, on_end, ms, 0);
    at_net_run(net);
    for (int i = 0; i < count; i++) {
        uv_close((uv_handle_t *)&workers[i].timer, NULL);
    }
    uv_close((uv_handle_t *)&end_timer, NULL);
    at_net_destroy(net);
    printf("%s workers=%d opens=%ld", mode_names[mode], count, opens);
    print_reasons(reasons);
    free(workers);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 4) {
        uint64_t ms = strtoull(argv[3], NULL, 10) * 1000;
        if (strcmp(argv[1], "server") == 0) {
            return run_server(argv[2], ms);
        }
        int count = argc > 4 ? atoi(argv[4]) : 1;
        for (mode = 0; mode < MODES; mode++) {
            if (count > 0 && strcmp(argv[1], mode_names[mode]) == 0) {
                return run_workers(argv[2], ms, count);
            }
        }
    }
    fprintf(stderr, "usage: netload server ADDR SECONDS\n"
                    "       netload healthy|slow|dead|churn ADDR SECONDS COUNT\n");
    return 2;
}
