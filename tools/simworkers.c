/* Pretends to be many workers, for tools/cluster-load.py, which starts it.
 *
 *   simworkers certs DIR CLUSTER WORKERS MASTERS   makes the CA of a cluster and every certificate, in DIR
 *   simworkers run DIR FIRST COUNT MASTER...
 *
 * Each worker has a session with the masters of its own, with its own
 * certificate, as a real one has. What it does not have is containers: a task
 * that it is given runs a moment later, and ends when it is asked to stop. It
 * runs until its input ends, and then prints one line: how often it
 * connected, how many tasks it was given, how many of those it had already,
 * and how much of a CPU it took.
 *
 * Unlike a real worker it keeps nothing on disk, and does not check the proof
 * that comes with a task. */
#include "atlas/msg.h"
#include "atlas/session.h"
#include "atlas/tls.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define DAYS           60
#define TURN_MS        5    /* between two looks at every worker */
#define START_MS       200  /* what creating a container takes */
#define MAX_BACKOFF_MS 5000 /* as in src/worker/masters.c */

typedef struct sim_task {
    struct sim_task *next;
    char             owner[AT_ID_MAX + 1], id[AT_ID_MAX + 1];
    uint8_t          state;
    uint64_t         runs_at; /* while it starts */
} sim_task;

typedef struct {
    at_net    *net;
    at_client *client;
    sim_task  *tasks;
    int        starting; /* tasks */
} sim_worker;

static long          connects, starts, doubles;
static volatile long input_ended; /* set by the thread that reads it */

/* ---- certificates ---- */

static void issue(const char *dir, const char *role, const char *id) {
    char ca[512], out[512], error[512];
    snprintf(ca, sizeof ca, "%s/ca", dir);
    snprintf(out, sizeof out, "%s/%s", dir, id);
    if (!at_cert_issue(ca, role, id, out, DAYS, error, sizeof error)) {
        at_die("%s: %s", id, error);
    }
}

static int make_certs(const char *dir, const char *cluster, int workers, int masters) {
    char ca[512], id[32], error[512];
    snprintf(ca, sizeof ca, "%s/ca", dir);
    if (!at_cert_create_ca(ca, cluster, error, sizeof error)) {
        at_die("%s: %s", ca, error);
    }

    issue(dir, "manager", "load");
    issue(dir, "manager", "watcher");
    issue(dir, "admin", "admin");
    for (int i = 1; i <= masters; i++) {
        snprintf(id, sizeof id, "m%d", i);
        issue(dir, "master", id);
    }
    for (int i = 0; i < workers; i++) {
        snprintf(id, sizeof id, "w%d", i);
        issue(dir, "worker", id);
    }
    return 0;
}

/* ---- tasks ---- */

static sim_task **find(sim_worker *w, const at_task_ref *ref) {
    sim_task **t = &w->tasks;
    while (*t && (strcmp((*t)->id, ref->id) != 0 || strcmp((*t)->owner, ref->owner) != 0)) {
        t = &(*t)->next;
    }
    return t;
}

static at_task_status status_of(const sim_task *t) {
    return (at_task_status){
        { t->owner, t->id },
        t->state,
        0,
        "",
        AT_HEALTH_UNCHECKED
    };
}

static void send_status(const sim_worker *w, const at_task_status *s) {
    at_buf b = { 0 };
    if (at_encode_task_status(&b, s) == AT_OK) {
        at_client_send(w->client, AT_MSG_TASK_STATUS, 0, &b);
    }
    at_buf_free(&b);
}

static void set_state(const sim_worker *w, sim_task *t, uint8_t state) {
    t->state         = state;
    at_task_status s = status_of(t);
    send_status(w, &s);
}

static void start_task(sim_worker *w, const at_task_start *m) {
    at_task_ref ref = { m->owner, m->task.id };
    if (*find(w, &ref)) {
        doubles++;
        return;
    }

    sim_task *t = at_xcalloc(1, sizeof *t);
    snprintf(t->owner, sizeof t->owner, "%s", m->owner);
    snprintf(t->id, sizeof t->id, "%s", m->task.id);
    t->runs_at = uv_hrtime() / 1000000 + START_MS;
    t->next    = w->tasks;
    w->tasks   = t;
    w->starting++;
    starts++;
    set_state(w, t, AT_TASK_STARTING);
}

static void stop_task(sim_worker *w, const at_task_ref *ref) {
    sim_task *t = *find(w, ref);
    if (!t) {
        at_task_status s = { *ref, AT_TASK_FAILED, -1, "the worker does not have this task", AT_HEALTH_UNCHECKED };
        send_status(w, &s);
    } else if (t->state <= AT_TASK_RUNNING) {
        w->starting -= t->state == AT_TASK_STARTING;
        set_state(w, t, AT_TASK_EXITED);
    }
}

static void forget_task(sim_worker *w, const at_task_ref *ref) {
    sim_task **at = find(w, ref), *t = *at;
    if (t && t->state > AT_TASK_RUNNING) {
        *at = t->next;
        free(t);
    }
}

/* Lets the tasks run whose containers would be there by now. */
static void run_started(sim_worker *w, uint64_t now) {
    for (sim_task *t = w->starting ? w->tasks : NULL; t; t = t->next) {
        if (t->state == AT_TASK_STARTING && t->runs_at <= now) {
            w->starting--;
            set_state(w, t, AT_TASK_RUNNING);
        }
    }
}

/* ---- the session ---- */

static void on_ready(at_client *c, void *ctx) {
    const sim_worker *w = ctx;
    uint32_t          n = 0;
    for (const sim_task *t = w->tasks; t; t = t->next) {
        n++;
    }

    at_task_status *list = at_xcalloc(n + 1, sizeof *list);
    n                    = 0;
    for (const sim_task *t = w->tasks; t; t = t->next) {
        list[n++] = status_of(t);
    }

    at_node_report r = {
        .os = "linux", .arch = "amd64", .total = { 64000, 256ull << 30 },
                .tasks = list, .ntasks = n, .address = ""
    };
    at_buf b = { 0 };
    connects++;
    if (at_encode_node_report(&b, &r) != AT_OK || at_client_send(c, AT_MSG_NODE_REPORT, 0, &b) != AT_OK) {
        at_die("cannot report a node");
    }
    at_buf_free(&b);
    free(list);
}

static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    at_arena      arena = { 0 };
    at_task_proof proof;
    at_task_ref   ref;
    if (f->type == AT_MSG_TASK_START && at_decode_task_proof(&arena, f->data, f->len, &proof) == AT_OK) {
        start_task(ctx, &proof.start);
    } else if (f->type == AT_MSG_TASK_STOP && at_decode_task_ref(&arena, f->data, f->len, &ref) == AT_OK) {
        stop_task(ctx, &ref);
    } else if (f->type == AT_MSG_TASK_FORGET && at_decode_task_ref(&arena, f->data, f->len, &ref) == AT_OK) {
        forget_task(ctx, &ref);
    }
    at_arena_free(&arena);
}

static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    at_die("a master refused a worker: %s", message);
}

static void on_down(at_client *c, int reason, void *ctx) {
    /* Its tasks go on, and the session connects again by itself. */
    (void)c;
    (void)reason;
    (void)ctx;
}

/* ---- all of them ---- */

static void read_input(void *arg) {
    (void)arg;
    while (getchar() != EOF) {
    }
    input_ended = 1;
}

static void open_worker(sim_worker *w, const char *dir, int number, const char *const *masters, int nmasters) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal, NULL };
    char                            id[32], tls[512];
    snprintf(id, sizeof id, "w%d", number);
    snprintf(tls, sizeof tls, "%s/%s", dir, id);

    /* A network has one certificate, so each worker has its own. */
    w->net              = at_open_net(tls);
    at_client_options o = { .masters = masters, .nmasters = (size_t)nmasters, .id = id, .role = AT_ROLE_WORKER, .max_backoff_ms = MAX_BACKOFF_MS };
    w->client           = at_client_start(w->net, &o, &handlers, w);
    if (!w->client) {
        at_die("the address of a master is not valid");
    }
}

static void print_result(double seconds) {
    uv_rusage_t u;
    uv_getrusage(&u);
    double cpu = (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
    printf("connects=%ld starts=%ld doubles=%ld cpu=%.0f\n", connects, starts, doubles, 100 * cpu / seconds);
}

static int run(const char *dir, int first, int count, const char *const *masters, int nmasters) {
    sim_worker *workers = at_xcalloc((size_t)count, sizeof *workers);
    uint64_t    began   = uv_hrtime();
    uv_thread_t reader;
    for (int i = 0; i < count; i++) {
        open_worker(&workers[i], dir, first + i, masters, nmasters);
    }
    if (uv_thread_create(&reader, read_input, NULL) != 0) {
        at_die("cannot start a thread");
    }

    /* The networks take turns. */
    while (!input_ended) {
        uint64_t now = uv_hrtime() / 1000000;
        for (int i = 0; i < count; i++) {
            uv_run(at_net_loop(workers[i].net), UV_RUN_NOWAIT);
            run_started(&workers[i], now);
        }
        uv_sleep(TURN_MS);
    }

    /* What is left goes with the process. */
    print_result((double)(uv_hrtime() - began) / 1e9);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 6 && strcmp(argv[1], "certs") == 0) {
        return make_certs(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]));
    }
    if (argc >= 6 && strcmp(argv[1], "run") == 0 && atoi(argv[4]) > 0) {
        return run(argv[2], atoi(argv[3]), atoi(argv[4]), (const char *const *)&argv[5], argc - 5);
    }
    fprintf(stderr, "usage: simworkers certs DIR CLUSTER WORKERS MASTERS\n"
                    "       simworkers run DIR FIRST COUNT MASTER...\n");
    return 2;
}
