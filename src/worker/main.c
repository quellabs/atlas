/* atlas worker: runs this node's tasks as Docker containers.
 *
 * Containers are labelled with their task, so they survive the worker: it finds
 * them again when it starts. Every two seconds it compares what Docker has with
 * what it thinks is running, so no exit can be missed for long. */
#include "worker/docker.h"
#include "worker/login.h"
#include "worker/label.h"
#include "atlas/session.h"
#include "atlas/state.h"
#include "cli/config.h"
#include "cli/programs.h"
#include "core/util.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"
#include "upgrade/updater.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#define MAX_BACKOFF_MS 5000 /* when a master fails, the others must not declare us lost */
#define POLL_MS        2000
#define DOCKER_MS      60000
#define DNS_MAX        3 /* programs use no more (resolv.conf(5)) */
#define PULL_MS        (30 * 60 * 1000)
#define NAME_MAX_LEN   (2 * AT_ID_MAX + 16)

typedef struct task {
    struct task *next;
    char         owner[AT_ID_MAX + 1], id[AT_ID_MAX + 1];
    char         name[NAME_MAX_LEN]; /* of the container */
    at_arena     arena;
    at_task      spec;   /* image is NULL if we found the container and were not sent the task */
    char        *record; /* what it is, see label.h; or NULL if the container does not tell */
    uint8_t      state;
    int32_t      exit_code;
    char         message[512];
    uint8_t      health; /* enum at_health */
    int          busy;   /* a Docker request is in progress; do not free */
    int          pulled;
    uint64_t     login_id; /* it waits for a login, which it asked for with this ID; or 0 */
    int          stop;
    int          forgotten;  /* the master has recorded how it ended */
    uint64_t     forget_at;  /* when to remove the container */
    uint64_t     settled_at; /* older container lists do not apply */
} task;

static at_net    *net;
static uv_loop_t *loop;
static at_docker *docker;
static at_client *client;
static task      *tasks;
static uv_timer_t poll_timer;
static int        polling;
static uint64_t   poll_started;
static int        docker_down;
static int        exit_status;

static const char  *cluster; /* its name, from the CA */
static char         node[AT_ID_MAX + 1];
static const char  *masters[16];
static size_t       nmasters;
static uint64_t     keep_ms = 600000;
static at_resources total; /* 0 = ask Docker */
static const char  *volumes[AT_MAX_VOLUMES], *volume_paths[AT_MAX_VOLUMES];
static uint32_t     nvolumes;
static const char  *address;      /* where others reach this machine; NULL = find out */
static const char  *dns[DNS_MAX]; /* what containers ask for names; none = as Docker has it */
static size_t       ndns;
static char         os[AT_ID_MAX + 1], arch[AT_ID_MAX + 1];

/* ---- tasks ---- */

/**
 * Finds a task.
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @return       the task, or NULL
 */
static task *find_task(const char *owner, const char *id) {
    for (task *t = tasks; t; t = t->next) {
        if (strcmp(t->id, id) == 0 && strcmp(t->owner, owner) == 0) {
            return t;
        }
    }
    return NULL;
}

/**
 * Adds a task, without starting anything.
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @return       the new task
 */
static task *add_task(const char *owner, const char *id) {
    task *t = at_xcalloc(1, sizeof *t);
    snprintf(t->owner, sizeof t->owner, "%s", owner);
    snprintf(t->id, sizeof t->id, "%s", id);
    /* IDs have no capitals, so this cannot clash with another owner and ID. */
    snprintf(t->name, sizeof t->name, "atlas-%s-T-%s", owner, id);
    t->next = tasks;
    tasks   = t;
    return t;
}

/**
 * Forgets a task. Nothing may be in progress for it.
 * @param t  the task
 */
static void remove_task(task *t) {
    task **at = &tasks;
    while (*at != t) {
        at = &(*at)->next;
    }
    *at = t->next;
    at_arena_free(&t->arena);
    free(t->record);
    free(t);
}

/**
 * Describes a task's state for the master.
 * @param t  the task
 * @return   the status, which points into the task
 */
static at_task_status status_of(const task *t) {
    at_task_status s = {
        { t->owner, t->id },
        t->state,
        t->exit_code,
        t->message,
        t->health
    };
    if (t->spec.ncheck && s.health == AT_HEALTH_UNCHECKED) {
        s.health = AT_HEALTH_UNKNOWN;
    }
    return s;
}

/**
 * Sends a task's status to the master. If we are disconnected it is dropped:
 * the report after reconnecting covers it.
 * @param s  the status
 */
static void send_status(const at_task_status *s) {
    at_buf b = { 0 };
    /* If we are disconnected, the report after reconnecting covers it. */
    if (client && at_encode_task_status(&b, s) == AT_OK) {
        at_client_send(client, AT_MSG_TASK_STATUS, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Moves a task to another state and tells the master. Does nothing if it
 * cannot move there.
 * @param t          the task
 * @param state      the new state
 * @param exit_code  the container's exit code, if it ended
 * @param message    the reason, or ""
 */
static void set_state(task *t, uint8_t state, int32_t exit_code, const char *message) {
    t->settled_at = uv_hrtime();
    if (at_task_transition(t->state, state) != AT_TRANSITION_CHANGED) {
        return;
    }

    t->state     = state;
    t->exit_code = exit_code;
    snprintf(t->message, sizeof t->message, "%s", message);
    at_log("task %s/%s is %s%s%s", t->owner, t->id, at_task_state_name(state), *message ? ": " : "", message);
    at_task_status s = status_of(t);
    send_status(&s);
}

/**
 * Notes that no Docker request is in progress for a task any more.
 * @param t  the task
 */
static void idle(task *t) {
    t->busy       = 0;
    t->settled_at = uv_hrtime();
}

/* ---- Docker ---- */

/**
 * Sends a request about a task's container, and marks the task busy.
 * @param t        the task
 * @param method   the HTTP method
 * @param suffix   what follows the container's name in the path
 * @param timeout  in milliseconds
 * @param cb       called with the result and the task
 */
static void container_request(task *t, const char *method, const char *suffix, uint32_t timeout, at_docker_cb cb) {
    char path[NAME_MAX_LEN + 64];
    snprintf(path, sizeof path, "/containers/%s%s", t->name, suffix);
    t->busy = 1;
    at_docker_request(docker, method, path, NULL, timeout, 0, cb, t);
}

/**
 * Encodes text for use in a URL.
 * @param s  the text
 * @return   the encoded text, to be freed
 */
static char *url_encode(const char *s) {
    char *out = at_xcalloc(strlen(s) * 3 + 1, 1), *p = out;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c)) {
            *p++ = (char)c;
        } else {
            p += sprintf(p, "%%%02X", c);
        }
    }
    return out;
}

/**
 * Extracts Docker's error text, from {"message": "..."}.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param out     set to the text
 * @param size    room in out
 */
static void error_text(int status, const char *body, size_t len, char *out, size_t size) {
    if (status == 0) {
        snprintf(out, size, "cannot reach Docker");
        return;
    }

    yyjson_doc *doc = yyjson_read(body, len, 0);
    const char *m   = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "message"));
    if (m) {
        snprintf(out, size, "%s", m);
    } else {
        snprintf(out, size, "Docker returned status %d", status);
    }
    yyjson_doc_free(doc);
}

/* ---- starting: create, pull if needed, start ---- */

static void create(task *t);

/**
 * Called when a container has been removed. If that failed, the poll tries
 * again.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_cleaned_up(int status, const char *body, size_t len, void *ctx) {
    (void)status;
    (void)body;
    (void)len;
    idle(ctx); /* if it failed, the poll tries again */
}

/**
 * Gives up on starting a task, and removes its container.
 * @param t        the task
 * @param message  the reason
 */
static void fail_start(task *t, const char *message) {
    set_state(t, AT_TASK_FAILED, -1, message);
    container_request(t, "DELETE", "?force=1&v=1", DOCKER_MS, on_cleaned_up);
}

/**
 * Gives up on starting a task because of what Docker answered.
 * @param t       the task
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 */
static void fail_docker(task *t, int status, const char *body, size_t len) {
    char text[sizeof t->message];
    error_text(status, body, len, text, sizeof text);
    fail_start(t, text);
}

/**
 * Checks whether a task was stopped while it was starting, and if so gives up
 * on it.
 * @param t  the task
 * @return   nonzero if it was stopped
 */
static int stop_wanted(task *t) {
    if (t->stop) {
        fail_start(t, "stopped before it started");
    }
    return t->stop;
}

static void stop_task(task *t);

/**
 * Called when Docker has started a container.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_started(int status, const char *body, size_t len, void *ctx) {
    task *t = ctx;
    if (status != 204 && status != 304) {
        fail_docker(t, status, body, len);
        return;
    }
    set_state(t, AT_TASK_RUNNING, 0, "");
    idle(t);
    if (t->stop) {
        stop_task(t);
    }
}

/**
 * Called when a pull has ended: creates the container, unless it failed.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_pulled(int status, const char *body, size_t len, void *ctx) {
    task *t = ctx;
    if (stop_wanted(t)) {
        return;
    }
    if (status != 200) {
        fail_docker(t, status, body, len);
        return;
    }

    /* Progress arrives as one JSON object per line; a failure is one of them. */
    char error[400] = "";
    for (const char *line = body, *end; line < body + len && !error[0]; line = end + 1) {
        end = memchr(line, '\n', (size_t)(body + len - line));
        if (!end) {
            end = body + len;
        }

        yyjson_doc *doc = yyjson_read(line, (size_t)(end - line), 0);
        const char *e   = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "error"));
        if (e) {
            snprintf(error, sizeof error, "cannot pull the image: %s", e);
        }
        yyjson_doc_free(doc);
    }

    if (error[0]) {
        fail_start(t, error);
        return;
    }
    t->pulled = 1;
    create(t);
}

/**
 * Pulls a task's image.
 * @param t      the task
 * @param login  the login for its registry, or NULL
 */
static void pull(task *t, const at_login *login) {
    const char *image = t->spec.image, *slash = strrchr(image, '/');
    /* Without a tag, Docker would pull every tag there is. */
    int    tagged = strchr(slash ? slash : image, ':') || strchr(image, '@');
    char  *name   = url_encode(image);
    size_t cap    = strlen(name) + 64;
    char  *path   = at_xcalloc(1, cap);
    snprintf(path, cap, "/images/create?fromImage=%s%s", name, tagged ? "" : "&tag=latest");

    char *header = login ? at_login_header(login) : NULL;
    at_log("pulling %s%s%s", image, login ? ", logged in as " : "", login ? login->username : "");
    at_docker_pull(docker, path, header, PULL_MS, on_pulled, t);
    free(header);
    free(path);
    free(name);
}

/**
 * Asks the master for the login that the image of a task takes. If we are
 * disconnected, we ask again once we are back.
 * @param t  the task
 */
static void ask_login(task *t) {
    static uint64_t last;
    at_task_ref     ref = { t->owner, t->id };
    at_buf          b   = { 0 };
    t->login_id         = ++last;
    if (at_encode_task_ref(&b, &ref) == AT_OK) {
        at_client_send(client, AT_MSG_LOGIN_GET, t->login_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the master's answer with a login: pulls the image.
 * @param f  the message
 */
static void handle_login(const at_frame *f) {
    /* The task that asked for it, with the ID of this answer. */
    at_arena arena = { 0 };
    at_login m;
    task    *t = tasks;
    while (t && (!t->login_id || t->login_id != f->request_id)) {
        t = t->next;
    }

    if (t && at_decode_login(&arena, f->data, f->len, &m) == AT_OK) {
        t->login_id = 0;
        if (!stop_wanted(t)) {
            pull(t, *m.username ? &m : NULL);
        }
    }
    at_arena_free(&arena);
}

/**
 * Called when Docker has tried a login.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the request's ID
 */
static void on_login_checked(int status, const char *body, size_t len, void *ctx) {
    char   error[512] = "";
    at_buf b          = { 0 };
    if (status != 200 && status != 204) {
        error_text(status, body, len, error, sizeof error);
    }
    at_master_result m = { !*error, error };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_LOGIN_CHECKED, (uint64_t)(uintptr_t)ctx, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the master's question whether a login works.
 * @param f  the message
 */
static void handle_login_check(const at_frame *f) {
    at_arena arena = { 0 };
    at_login m;
    char    *json = at_decode_login(&arena, f->data, f->len, &m) == AT_OK ? at_login_json(&m) : NULL;
    if (json) {
        at_docker_request(docker, "POST", "/auth", json, DOCKER_MS, 0, on_login_checked, (void *)(uintptr_t)f->request_id);
    }
    free(json);
    at_arena_free(&arena);
}

/**
 * Called when Docker has created a container, or could not. Starts it, or
 * pulls the image if that was missing.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_created(int status, const char *body, size_t len, void *ctx) {
    task *t = ctx;
    if (stop_wanted(t)) {
        return;
    }
    if (status == 201 || status == 409) {
        container_request(t, "POST", "/start", DOCKER_MS, on_started); /* 409: it exists */
    } else if (status == 404 && !t->pulled) {
        ask_login(t);
    } else {
        fail_docker(t, status, body, len);
    }
}

/**
 * Finds a volume that this node offers.
 * @param name  its name
 * @return      the path of its file or directory, or NULL
 */
static const char *find_volume(const char *name) {
    for (uint32_t i = 0; i < nvolumes; i++) {
        if (strcmp(volumes[i], name) == 0) {
            return volume_paths[i];
        }
    }
    return NULL;
}

/**
 * Checks whether a file or directory exists, where Docker would not.
 * @param path  its path
 * @return      nonzero if it does, or if Docker will check it
 */
static int path_exists(const char *path) {
#ifdef _WIN32
    /* Docker Desktop creates a directory that does not exist. */
    uv_fs_t req;
    int     r = uv_fs_stat(NULL, &req, path, NULL);
    uv_fs_req_cleanup(&req);
    return r == 0;
#else
    (void)path; /* if the worker is in a container itself, only Docker can tell */
    return 1;
#endif
}

/**
 * Checks whether this node has the volumes that a task needs.
 * @param s      the task
 * @param error  set to what is wrong, if anything
 * @param size   its size
 * @return       nonzero if it has
 */
static int check_volumes(const at_task *s, char *error, size_t size) {
    for (uint32_t i = 0; i < s->nmounts; i++) {
        const char *path = find_volume(s->mounts[i].volume);
        if (!path) {
            snprintf(error, size, "this node has no volume %s", s->mounts[i].volume);
            return 0;
        }

        // cppcheck-suppress knownConditionTrueFalse ; not on Windows
        if (!path_exists(path)) {
            snprintf(error, size, "volume %s: %s does not exist", s->mounts[i].volume, path);
            return 0;
        }
    }
    return 1;
}

/**
 * Describes the volumes a container is to have, and when Docker may kill it.
 * As mounts rather than "Binds": with those Docker would create a directory
 * that does not exist.
 * @param doc   the JSON document
 * @param root  the description of the container
 * @param host  its "HostConfig"
 * @param s     the task
 */
static void add_mounts(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_task *s) {
    yyjson_mut_val *mounts = yyjson_mut_obj_add_arr(doc, host, "Mounts");
    for (uint32_t i = 0; i < s->nmounts; i++) {
        yyjson_mut_val *m = yyjson_mut_arr_add_obj(doc, mounts);
        yyjson_mut_obj_add_str(doc, m, "Type", "bind");
        yyjson_mut_obj_add_str(doc, m, "Source", find_volume(s->mounts[i].volume));
        yyjson_mut_obj_add_str(doc, m, "Target", s->mounts[i].path);
        yyjson_mut_obj_add_bool(doc, m, "ReadOnly", s->mounts[i].read_only);
    }

    /* Docker remembers this, so it also counts after the worker restarts. */
    uint32_t ms = s->stop_ms ? s->stop_ms : AT_DEFAULT_STOP_MS;
    yyjson_mut_obj_add_uint(doc, root, "StopTimeout", (ms + 999) / 1000);
}

/**
 * Describes a task's health check, if it has one. Docker carries it out, and
 * tells the outcome in its list of containers.
 * @param doc     the JSON document
 * @param root    the description of the container
 * @param labels  its "Labels"
 * @param s       the task
 */
static void add_check(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *labels, const at_task *s) {
    if (!s->ncheck) {
        return;
    }
    yyjson_mut_val *check = yyjson_mut_obj_add_obj(doc, root, "Healthcheck");
    yyjson_mut_val *test  = yyjson_mut_obj_add_arr(doc, check, "Test");
    yyjson_mut_arr_add_str(doc, test, "CMD");
    for (uint32_t i = 0; i < s->ncheck; i++) {
        yyjson_mut_arr_add_str(doc, test, s->check[i]);
    }

    /* In nanoseconds. At first it checks every second, so that a copy that
     * starts fast counts as healthy fast; before version 25 Docker ignores
     * that. */
    uint64_t second = 1000000000u;
    yyjson_mut_obj_add_uint(doc, check, "Interval", s->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "Timeout", s->check_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartPeriod", s->grace_ms * (second / 1000));
    yyjson_mut_obj_add_uint(doc, check, "StartInterval", second);
    yyjson_mut_obj_add_uint(doc, check, "Retries", 3);

    /* An image can have a check of its own, which is not ours to act on. */
    yyjson_mut_obj_add_str(doc, labels, "atlas.check", "1");
}

/**
 * Describes where a container looks up names.
 * @param doc   the JSON document
 * @param host  its "HostConfig"
 */
static void add_dns(yyjson_mut_doc *doc, yyjson_mut_val *host) {
    if (!ndns) {
        return;
    }
    yyjson_mut_obj_add_val(doc, host, "Dns", yyjson_mut_arr_with_str(doc, dns, ndns));

    /* If one is away, many programs wait for five seconds before they ask the
     * next one, each time (resolv.conf(5)). */
    yyjson_mut_arr_add_str(doc, yyjson_mut_obj_add_arr(doc, host, "DnsOptions"), "timeout:1");
}

/**
 * Describes the ports of a container: each is exposed, and bound to a port of
 * this machine. A port of the container may be bound to several.
 * @param doc   the JSON document
 * @param root  the description of the container
 * @param host  its "HostConfig"
 * @param s     the task
 */
static void add_ports(yyjson_mut_doc *doc, yyjson_mut_val *root, yyjson_mut_val *host, const at_task *s) {
    yyjson_mut_val *exposed  = yyjson_mut_obj_add_obj(doc, root, "ExposedPorts");
    yyjson_mut_val *bindings = yyjson_mut_obj_add_obj(doc, host, "PortBindings");
    for (uint32_t i = 0; i < s->nports; i++) {
        char port[16], host_port[8];
        snprintf(port, sizeof port, "%u/%s", s->ports[i].container, s->ports[i].protocol == AT_UDP ? "udp" : "tcp");
        snprintf(host_port, sizeof host_port, "%u", s->ports[i].host);

        /* The first binding of a port also exposes it. */
        yyjson_mut_val *list = yyjson_mut_obj_get(bindings, port);
        if (!list) {
            list = yyjson_mut_arr(doc);
            yyjson_mut_obj_add(bindings, yyjson_mut_strcpy(doc, port), list);
            yyjson_mut_obj_add(exposed, yyjson_mut_strcpy(doc, port), yyjson_mut_obj(doc));
        }

        yyjson_mut_val *binding = yyjson_mut_arr_add_obj(doc, list);
        yyjson_mut_obj_add_strcpy(doc, binding, "HostPort", host_port);
        if (s->ports[i].local) {
            yyjson_mut_obj_add_str(doc, binding, "HostIp", "127.0.0.1");
        }
    }
}

/**
 * Describes a task's container the way Docker wants it.
 * @param t  the task
 * @return   the JSON, to be freed, or NULL if the task contains text that is
 *           not UTF-8
 */
static char *container_json(const task *t) {
    const at_task  *s    = &t->spec;
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "Image", s->image);
    if (s->nargs) {
        yyjson_mut_obj_add_val(doc, root, "Cmd", yyjson_mut_arr_with_str(doc, s->args, s->nargs));
    }
    if (s->nenv) {
        yyjson_mut_obj_add_val(doc, root, "Env", yyjson_mut_arr_with_str(doc, s->env, s->nenv));
    }

    yyjson_mut_val *labels = yyjson_mut_obj_add_obj(doc, root, "Labels");
    yyjson_mut_obj_add_str(doc, labels, "atlas.cluster", cluster);
    yyjson_mut_obj_add_str(doc, labels, "atlas.node", node);
    yyjson_mut_obj_add_str(doc, labels, "atlas.owner", t->owner);
    yyjson_mut_obj_add_str(doc, labels, "atlas.task", t->id);
    yyjson_mut_obj_add_str(doc, labels, "atlas.record", t->record);

    yyjson_mut_val *host = yyjson_mut_obj_add_obj(doc, root, "HostConfig");
    yyjson_mut_obj_add_uint(doc, host, "NanoCpus", (uint64_t)s->resources.cpu_milli * 1000000u);
    yyjson_mut_obj_add_uint(doc, host, "Memory", s->resources.memory);
    add_ports(doc, root, host, s);
    add_mounts(doc, root, host, s);
    add_dns(doc, host);
    add_check(doc, root, labels, s);

    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

/**
 * Creates a task's container, the first step in starting it.
 * @param t  the task
 */
static void create(task *t) {
    char error[512];
    t->busy = 1;
    if (!check_volumes(&t->spec, error, sizeof error)) {
        fail_start(t, error);
        return;
    }

    char *json = container_json(t);
    if (!json) {
        fail_start(t, "the task contains text that is not UTF-8");
        return;
    }
    char path[NAME_MAX_LEN + 64];
    snprintf(path, sizeof path, "/containers/create?name=%s", t->name);
    at_docker_request(docker, "POST", path, json, DOCKER_MS, 0, on_created, t);
    free(json);
}

/* ---- stopping ---- */

/**
 * Called when Docker has tried to stop a container. The poll sees it exit, or
 * tries again.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_stopped(int status, const char *body, size_t len, void *ctx) {
    (void)status;
    (void)body;
    (void)len;
    idle(ctx); /* the poll sees it exit, or tries again */
}

/**
 * Stops a task. If a request is in progress for it, whoever handles that will
 * check for the stop.
 * @param t  the task
 */
static void stop_task(task *t) {
    if (t->busy || at_task_final(t->state)) {
        return; /* whoever is busy with it will check */
    }
    if (t->state == AT_TASK_RUNNING) {
        /* We may not know how long Docker will wait before it kills it. */
        container_request(t, "POST", "/stop", AT_MAX_STOP_MS + 30000, on_stopped);
    } else {
        fail_start(t, "stopped before it started");
    }
}

/* ---- watching containers ---- */

/**
 * Called with the details of a container that is no longer running: records
 * how it ended.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_inspected(int status, const char *body, size_t len, void *ctx) {
    task *t = ctx;
    idle(t);
    if (status != 200) {
        return; /* the poll tries again */
    }

    yyjson_doc *doc   = yyjson_read(body, len, 0);
    yyjson_val *state = yyjson_obj_get(yyjson_doc_get_root(doc), "State");
    if (state && !yyjson_get_bool(yyjson_obj_get(state, "Running"))) {
        int oom = yyjson_get_bool(yyjson_obj_get(state, "OOMKilled"));
        set_state(t, AT_TASK_EXITED, yyjson_get_int(yyjson_obj_get(state, "ExitCode")), oom ? "out of memory" : "");
    }
    yyjson_doc_free(doc);
}

/**
 * Called when Docker has removed the container of a task that has ended.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_removed(int status, const char *body, size_t len, void *ctx) {
    (void)body;
    (void)len;
    task *t = ctx;
    if (status == 204 || status == 404) {
        remove_task(t);
    } else {
        idle(t);
    }
}

/**
 * Looks up a label of a container.
 * @param container  an entry of Docker's list
 * @param key        the label's name
 * @return           the value, or NULL
 */
static const char *label(yyjson_val *container, const char *key) {
    return yyjson_get_str(yyjson_obj_get(yyjson_obj_get(container, "Labels"), key));
}

/**
 * Tells how a container's health check went.
 * @param container  an entry of Docker's list
 * @return           an at_health
 */
static uint8_t health_of(yyjson_val *container) {
    if (!label(container, "atlas.check")) {
        return AT_HEALTH_UNCHECKED;
    }

    /* For instance "Up 2 hours (healthy)". */
    const char *text = yyjson_get_str(yyjson_obj_get(container, "Status"));
    if (text && strstr(text, "(healthy)")) {
        return AT_HEALTH_GOOD;
    }
    return text && strstr(text, "(unhealthy)") ? AT_HEALTH_BAD : AT_HEALTH_UNKNOWN;
}

/**
 * Notes how the health check of a task went, and tells the master if that has
 * changed.
 * @param t       the task
 * @param health  an at_health
 */
static void set_health(task *t, uint8_t health) {
    if (t->state != AT_TASK_RUNNING || t->health == health) {
        return;
    }
    t->health = health;
    if (health == AT_HEALTH_BAD) {
        at_log("task %s/%s fails its health check", t->owner, t->id);
    }
    at_task_status s = status_of(t);
    send_status(&s);
}

/**
 * Compares a task with its container, and does what is needed. May free the
 * task.
 * @param t      the task
 * @param state  the container's state according to Docker, or NULL if there
 *               is none
 */
static void check_task(task *t, const char *state) {
    int gone    = !state;
    int running = state && strcmp(state, "exited") != 0 && strcmp(state, "dead") != 0 && strcmp(state, "created") != 0 && strcmp(state, "removing") != 0;

    /* The container of a task that has ended goes: at once if it still runs,
     * and otherwise once the master has recorded how the task ended and the
     * container has been kept for long enough. Then the task is forgotten. */
    if (at_task_final(t->state)) {
        if (running) {
            container_request(t, "DELETE", "?force=1&v=1", DOCKER_MS, on_cleaned_up);
        } else if (t->forgotten && gone) {
            remove_task(t);
        } else if (t->forgotten && uv_now(loop) >= t->forget_at) {
            container_request(t, "DELETE", "?v=1", DOCKER_MS, on_removed);
        }
        return;
    }

    /* A running task without a container is lost; if the container has
     * stopped, Docker is asked how; and one that is to stop is stopped. */
    if (t->state != AT_TASK_RUNNING) {
        return;
    }
    if (gone) {
        set_state(t, AT_TASK_LOST, -1, "the container was removed");
    } else if (!running) {
        container_request(t, "GET", "/json", DOCKER_MS, on_inspected);
    } else if (t->stop) {
        stop_task(t);
    }
}

/**
 * Reads Docker's list of containers. Logs when Docker goes away and comes
 * back.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @return        the list, to be freed, or NULL if Docker did not give one
 */
static yyjson_doc *read_list(int status, const char *body, size_t len) {
    yyjson_doc *doc = status == 200 ? yyjson_read(body, len, 0) : NULL;
    if (!yyjson_is_arr(yyjson_doc_get_root(doc))) {
        yyjson_doc_free(doc);
        doc = NULL;
    }

    /* Say so when Docker goes away, and when it comes back. */
    if (!doc && !docker_down) {
        at_log("cannot list containers; is Docker running?");
    } else if (doc && docker_down) {
        at_log("Docker is back");
    }
    docker_down = !doc;
    return doc;
}

/**
 * Tells the session how many Atlas containers this node has, for when the
 * masters have been lost: see docs/recovery.md.
 */
static void count_containers(void) {
    uint32_t n = 0;
    for (const task *t = tasks; t; t = t->next) {
        n++;
    }
    if (client) {
        at_client_set_containers(client, n);
    }
}

/**
 * Finds a task's container in Docker's list, and notes how its health check
 * went if it runs.
 * @param list  Docker's list of containers
 * @param t     the task
 * @return      the container's state according to Docker, or NULL if there is
 *              none
 */
static const char *container_state(yyjson_val *list, task *t) {
    const char *state = NULL;
    size_t      i, n;
    yyjson_val *c;
    yyjson_arr_foreach(list, i, n, c) {
        const char *owner = label(c, "atlas.owner"), *id = label(c, "atlas.task");
        if (!owner || !id || strcmp(owner, t->owner) != 0 || strcmp(id, t->id) != 0) {
            continue;
        }

        state = yyjson_get_str(yyjson_obj_get(c, "State"));
        if (state && strcmp(state, "running") == 0) {
            set_health(t, health_of(c));
        }
    }
    return state;
}

/**
 * Called with the containers Docker has: checks every task against them.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_list(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    polling         = 0;
    yyjson_doc *doc = read_list(status, body, len);
    if (!doc) {
        return;
    }

    /* A task that is busy, or has changed since the list was asked for, waits
     * for the next poll. */
    for (task *t = tasks, *next; t; t = next) {
        next = t->next; /* check_task may free t */
        if (t->busy || t->settled_at >= poll_started) {
            continue;
        }
        check_task(t, container_state(yyjson_doc_get_root(doc), t));
    }
    yyjson_doc_free(doc);
    count_containers();
}

/**
 * Asks Docker for this node's containers.
 * @param cb  called with the list
 */
static void list_containers(at_docker_cb cb) {
    char filter[256];
    snprintf(filter, sizeof filter, "{\"label\":[\"atlas.cluster=%s\",\"atlas.node=%s\"]}", cluster, node);
    char *encoded = url_encode(filter);
    char  path[1024];
    snprintf(path, sizeof path, "/containers/json?all=1&filters=%s", encoded);
    free(encoded);
    at_docker_request(docker, "GET", path, NULL, DOCKER_MS, 0, cb, NULL);
}

/**
 * Starts a check of all containers, every two seconds.
 * @param timer  the timer
 */
static void on_poll(uv_timer_t *timer) {
    (void)timer;
    if (polling) {
        return;
    }
    polling      = 1;
    poll_started = uv_hrtime();
    list_containers(on_list);
}

/* ---- the master ---- */

/**
 * Finds out where other machines reach this one: at the address that it uses
 * to reach the master. That of the machine itself is of no use to others.
 * @param c     the session with the master
 * @param out   set to the address, or ""
 * @param size  room in out
 */
static void find_address(const at_client *c, char *out, size_t size) {
    at_conn_own_addr(at_client_conn(c), out, size);
    if (strncmp(out, "127.", 4) == 0 || strcmp(out, "::1") == 0) {
        *out = '\0';
    }
}

/**
 * Reports this node and its tasks to the master.
 * @param c  the session with the master
 */
static void send_report(at_client *c) {
    size_t n = 0;
    for (const task *t = tasks; t; t = t->next) {
        n++;
    }
    if (n > AT_MAX_REPORTED_TASKS) {
        at_die("too many containers to report");
    }

    at_task_status *list = at_xcalloc(n + 1, sizeof *list);
    n                    = 0;
    for (const task *t = tasks; t; t = t->next) {
        list[n++] = status_of(t);
    }

    /* Where others reach this machine, unless --address said so. */
    char found[64];
    find_address(c, found, sizeof found);
    at_node_report report = { os, arch, total, list, (uint32_t)n, volumes, nvolumes, address ? address : found };

    at_buf b = { 0 };
    int    r = at_encode_node_report(&b, &report);
    if (r != AT_OK) {
        at_die("cannot encode the node report (%d)", r);
    }
    at_client_send(c, AT_MSG_NODE_REPORT, 0, &b);
    at_buf_free(&b);
    free(list);
}

/**
 * Sends the master all tasks, and then the report again: it has lost all that
 * it knew. A task that has not started yet is given up. The master could never
 * have it started again, as we do not tell all of it.
 * @param c  the session with the master
 */
static void send_records(at_client *c) {
    for (task *t = tasks, *next; t; t = next) {
        next = t->next;
        if (t->state < AT_TASK_RUNNING) {
            t->stop = 1;
            stop_task(t);
            continue;
        }
        if (t->forgotten) {
            continue;
        }

        /* What the task is, as its container tells: see label.h. */
        at_buf b = { 0 };
        if (at_label_read(t->record, t->owner, t->id, &b)) {
            at_client_send(c, AT_MSG_TASK_RECORD, 0, &b);
        } else {
            at_log("warning: the container of task %s/%s does not say what the task is; the master cannot take it over", t->owner, t->id);
        }
        at_buf_free(&b);
    }
    send_report(c);
}

/**
 * Called after every connect.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    at_keeper_ready();
    (void)ctx;
    at_log("connected to the master");
    send_report(c);
    for (task *t = tasks; t; t = t->next) {
        if (t->login_id) {
            ask_login(t);
        }
    }
}

/**
 * Handles the master's request to start a task. Does nothing if the task is
 * already known, unless it was created but never started.
 * @param f  the message
 */
static void handle_start(const at_frame *f) {
    at_arena      arena = { 0 };
    at_task_proof m;
    if (at_decode_task_proof(&arena, f->data, f->len, &m) != AT_OK) {
        at_log("ignoring a bad start message");
        at_arena_free(&arena);
        return;
    }

    task *t = find_task(m.start.owner, m.start.task.id);
    if (!t) {
        t = add_task(m.start.owner, m.start.task.id);
    }
    if (t->state == AT_TASK_CLAIMED || t->busy || at_task_final(t->state) || t->state == AT_TASK_RUNNING) {
        at_arena_free(&arena); /* already handled; our report says where it is */
        return;
    }

    /* New, or created by a previous run of this worker but never started. */
    at_arena_free(&t->arena);
    t->arena = arena;
    t->spec  = m.start.task;
    free(t->record);
    t->record = at_label_write(&m);
    if (!t->state) {
        t->state = AT_TASK_CLAIMED;
    }

    set_state(t, AT_TASK_STARTING, 0, "");
    create(t);
}

/**
 * Stops a task, or forgets one that has ended.
 * @param type  AT_MSG_TASK_STOP or AT_MSG_TASK_FORGET
 * @param m     the task
 */
static void stop_or_forget(uint16_t type, const at_task_ref *m) {
    /* A task that we do not have cannot run: the master hears that it failed. */
    task *t = find_task(m->owner, m->id);
    if (!t && type == AT_MSG_TASK_STOP) {
        at_task_status s = { *m, AT_TASK_FAILED, -1, "the worker does not have this task", AT_HEALTH_UNCHECKED };
        send_status(&s);
        return;
    }

    if (t && type == AT_MSG_TASK_STOP) {
        t->stop = 1;
        stop_task(t);
        return;
    }

    /* The container is removed once it has been kept for long enough. */
    if (t && at_task_final(t->state) && !t->forgotten) {
        t->forgotten = 1;
        t->forget_at = uv_now(loop) + keep_ms;
    }
}

/**
 * Handles the master's requests to stop a task, and to forget one that has
 * ended.
 * @param f  the message
 */
static void handle_ref(const at_frame *f) {
    at_arena    arena = { 0 };
    at_task_ref m;
    if (at_decode_task_ref(&arena, f->data, f->len, &m) == AT_OK) {
        stop_or_forget(f->type, &m);
    }
    at_arena_free(&arena);
}

/* ---- the output of tasks ---- */

/**
 * Sends the output of a task.
 * @param id    the request's ID
 * @param ok    nonzero, or zero if it is not output but what went wrong
 * @param data  the output
 * @param len   its length; only the end is sent of what is too long
 */
static void send_log(uint64_t id, int ok, const char *data, size_t len) {
    size_t       skip = len > AT_MAX_LOG ? len - AT_MAX_LOG : 0;
    at_log_lines m    = { ok != 0, (const uint8_t *)data + skip, (uint32_t)(len - skip) };
    at_buf       b    = { 0 };
    if (at_encode_log_lines(&b, &m) == AT_OK) {
        at_client_send(client, AT_MSG_LOG, id, &b);
    }
    at_buf_free(&b);
}

/**
 * Called with the output of a container. Docker sends it in pieces, each after
 * eight bytes: which of the two streams it is from, three zeroes, its length.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the request's ID
 */
static void on_logs(int status, const char *body, size_t len, void *ctx) {
    uint64_t id = (uint64_t)(uintptr_t)ctx;
    if (status != 200) {
        char error[512];
        error_text(status, body, len, error, sizeof error);
        send_log(id, 0, error, strlen(error));
        return;
    }

    char  *out = at_xcalloc(1, len + 1);
    size_t n   = 0;
    while (len >= 8) {
        const uint8_t *head = (const uint8_t *)body;
        size_t         size = (size_t)head[4] << 24 | (size_t)head[5] << 16 | (size_t)head[6] << 8 | head[7];
        body += 8;
        len -= 8;

        /* A piece that is cut off is kept as far as it goes. */
        size = size < len ? size : len;
        memcpy(out + n, body, size);
        n += size;
        body += size;
        len -= size;
    }
    send_log(id, 1, out, n);
    free(out);
}

/**
 * Asks Docker for the output of a task, or tells the master that there is none.
 * @param id  the request's ID
 * @param m   the request
 */
static void ask_logs(uint64_t id, const at_log_request *m) {
    static const char gone[] = "its container has been removed";
    const task       *t      = find_task(m->task.owner, m->task.id);
    if (!t) {
        send_log(id, 0, gone, sizeof gone - 1);
        return;
    }

    char path[NAME_MAX_LEN + 96];
    snprintf(path, sizeof path, "/containers/%s/logs?stdout=1&stderr=1&tail=%u", t->name, (unsigned)m->lines);
    at_docker_request(docker, "GET", path, NULL, DOCKER_MS, 0, on_logs, (void *)(uintptr_t)id);
}

/**
 * Handles the master's request for the output of a task.
 * @param f  the message
 */
static void handle_logs(const at_frame *f) {
    at_arena       arena = { 0 };
    at_log_request m;
    if (at_decode_log_request(&arena, f->data, f->len, &m) == AT_OK) {
        ask_logs(f->request_id, &m);
    }
    at_arena_free(&arena);
}

/**
 * Handles a message from the master.
 * @param c    the session with the master
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    int upgrade = at_updater_message(net, c, f);
    if (upgrade != AT_UPDATER_OTHER) {
        if (upgrade == AT_UPDATER_RESTART) {
            at_net_stop(net);
        }
        return;
    }

    switch (f->type) {
    case AT_MSG_TASK_START:
        handle_start(f);
        break;
    case AT_MSG_TASK_STOP:
    case AT_MSG_TASK_FORGET:
        handle_ref(f);
        break;

    /* After a recovery: see docs/recovery.md. */
    case AT_MSG_RECORDS:
        send_records(c);
        break;
    case AT_MSG_JOINED:
        at_log("this node has joined the recovered cluster");
        at_client_joined(c);
        break;

    /* What this node keeps in case all masters are lost. */
    case AT_MSG_BLOCK_SET:
        at_client_set_blocks(c, f->data, f->len);
        break;

    case AT_MSG_LOGS:
        handle_logs(f);
        break;

    /* Logins for registries. */
    case AT_MSG_LOGIN:
        handle_login(f);
        break;
    case AT_MSG_LOGIN_CHECK:
        handle_login_check(f);
        break;

    default:
        at_log("ignoring message 0x%04x", f->type);
        break;
    }
}

/**
 * Called when the connection to the master is lost.
 * @param c       the session with the master
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    at_log("lost the master (%s); tasks keep running", at_close_reason_name(reason));
}

/**
 * Called when the master refuses this worker for good.
 * @param c        the session with the master
 * @param code     why, an at_reject_code
 * @param message  the same in words
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    at_log("the master refused this worker: %s", message);
    exit_status = 1;
    at_net_stop(net);
}

/* ---- startup: learn about Docker, adopt containers, connect ---- */

static uv_timer_t start_timer;
static void       retry_start(void);

/**
 * Takes over a container that a previous run left behind, unless Docker's list
 * lacks a valid task or a state for it, or that task is known already.
 * @param c  an entry of Docker's list
 * @return   nonzero if it was taken over
 */
static int adopt(yyjson_val *c) {
    const char *owner = label(c, "atlas.owner"), *id = label(c, "atlas.task");
    const char *state = yyjson_get_str(yyjson_obj_get(c, "State"));
    if (!at_id_valid(owner) || !at_id_valid(id) || !state || find_task(owner, id)) {
        return 0;
    }

    task *t = add_task(owner, id);
    /* If it has exited, the first poll finds out how. */
    t->state  = strcmp(state, "created") == 0 ? AT_TASK_STARTING : AT_TASK_RUNNING;
    t->health = health_of(c);

    const char *record = label(c, "atlas.record");
    if (record) {
        size_t size = strlen(record) + 1;
        t->record   = memcpy(at_xcalloc(1, size), record, size);
    }
    return 1;
}

/**
 * Called with the containers a previous run left behind: takes them over,
 * then connects to the master.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_adopt(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    yyjson_doc *doc = read_list(status, body, len);
    if (!doc) {
        retry_start();
        return;
    }

    size_t      i, n, adopted = 0;
    yyjson_val *c;
    yyjson_arr_foreach(yyjson_doc_get_root(doc), i, n, c) {
        if (adopt(c)) {
            adopted++;
        }
    }
    yyjson_doc_free(doc);
    at_log("node %s: %u.%03u CPUs, %llu MiB, %zu existing containers", node, (unsigned)(total.cpu_milli / 1000),
           (unsigned)(total.cpu_milli % 1000), (unsigned long long)(total.memory >> 20), adopted);

    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal };
    at_client_options               o        = { masters, nmasters, node, AT_ROLE_WORKER, 0, MAX_BACKOFF_MS, 0, at_config_instance_file("worker"), NULL, 0 };
    client                                   = at_client_start(net, &o, &handlers, NULL);
    if (!client) {
        at_die("a master address or the node name is not valid; or a master is on another machine, which takes --tls");
    }
    count_containers();
    uv_timer_start(&poll_timer, on_poll, POLL_MS, POLL_MS);
}

/**
 * Turns text into a valid ID, leaving out what does not belong in one.
 * @param out  set to the ID
 * @param s    the text, or NULL
 */
static void copy_id(char out[AT_ID_MAX + 1], const char *s) {
    size_t n = 0;
    for (; s && *s && n < AT_ID_MAX; s++) {
        char c     = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        int  alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (alnum || (n && (c == '.' || c == '_' || c == '-'))) {
            out[n++] = c;
        }
    }

    out[n] = 0;
    if (!n) {
        strcpy(out, "unknown");
    }
}

/**
 * Notes what this machine has, where --cpu and --memory did not say, and goes
 * on to take over the containers that a previous run left behind.
 * @param root    what Docker knows about this machine
 * @param cpus    how many CPUs it has
 * @param memory  how much memory, in bytes
 */
static void use_info(yyjson_val *root, uint64_t cpus, uint64_t memory) {
    if (!total.cpu_milli) {
        total.cpu_milli = (uint32_t)cpus * 1000;
    }
    if (!total.memory) {
        total.memory = memory;
    }
    copy_id(os, yyjson_get_str(yyjson_obj_get(root, "OSType")));
    copy_id(arch, yyjson_get_str(yyjson_obj_get(root, "Architecture")));
    list_containers(on_adopt);
}

/**
 * Called with what Docker knows about this machine.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     not used
 */
static void on_info(int status, const char *body, size_t len, void *ctx) {
    (void)ctx;
    yyjson_doc *doc    = status == 200 ? yyjson_read(body, len, 0) : NULL;
    yyjson_val *root   = yyjson_doc_get_root(doc);
    uint64_t    cpus   = yyjson_get_uint(yyjson_obj_get(root, "NCPU"));
    uint64_t    memory = yyjson_get_uint(yyjson_obj_get(root, "MemTotal"));

    if (!cpus || !memory) {
        if (!docker_down) {
            at_log("cannot reach Docker; retrying");
        }
        docker_down = 1;
        retry_start();
    } else {
        use_info(root, cpus, memory);
    }
    yyjson_doc_free(doc);
}

/**
 * Starts learning about this machine from Docker.
 * @param timer  the timer
 */
static void on_start(uv_timer_t *timer) {
    (void)timer;
    at_docker_request(docker, "GET", "/info", NULL, DOCKER_MS, 0, on_info, NULL);
}

/**
 * Tries again later, because Docker is not available yet.
 */
static void retry_start(void) {
    uv_timer_start(&start_timer, on_start, POLL_MS, 0);
}

/**
 * Stops the worker.
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    at_net_stop(net);
}

#define HELP "atlas worker --help"

static const char *const options[] = { "--master", "--name", "--tls", "--docker", "--cpu", "--memory", "--volume", "--keep", "--address", "--dns", NULL };

/**
 * Checks whether something is an IP address.
 * @param s  the text
 * @return   nonzero if it is
 */
static int is_ip(const char *s) {
    uint8_t bytes[16];
    return uv_inet_pton(AF_INET, s, bytes) == 0 || uv_inet_pton(AF_INET6, s, bytes) == 0;
}

/**
 * Explains the options and exits.
 */
static void usage(void) {
    printf("usage: atlas worker [FOLDER] [options]\n"
           "       atlas worker --create-config NAME\n"
           "The first starts a worker, with the settings in FOLDER. The second makes such a folder\n"
           "of the current cluster (see atlas connect), to copy to a server.\n");

    printf("\n"
           "  --master ADDR     may be repeated; default 127.0.0.1:7400\n"
           "  --name NODE       default: the host name\n"
           "  --tls DIR         certificates; default $ATLAS_TLS\n"
           "  --docker PATH     Docker's socket or named pipe\n");

    printf("  --cpu N           offer N CPUs; default: all\n"
           "  --memory SIZE     offer this much memory, e.g. 4g; default: all\n"
           "  --volume NAME=PATH  offer a file or directory of this machine, by that\n"
           "                    name; may be repeated\n");

    printf("  --address IP      where other machines reach this one; default: the address that it\n"
           "                    uses to reach the master\n"
           "  --dns IP          where containers look up names; may be repeated. See\n"
           "                    atlas manager names --help\n");

    printf("  --keep SECS       keep exited containers, and their logs; default 600\n"
           "  --leave           forget which instance of the cluster this worker belongs to, so\n"
           "                    that it can join another; see docs/recovery.md. Then stops\n");
    exit(0);
}

/**
 * Adds a volume that this node offers.
 * @param arg  the volume, as NAME=PATH
 * @return     nonzero if it is valid
 */
static int add_volume(const char *arg) {
    const char *path = strchr(arg, '=');
    if (!path || !path[1] || nvolumes == AT_MAX_VOLUMES) {
        return 0;
    }

    size_t len  = (size_t)(path - arg);
    char  *name = at_xcalloc(1, len + 1); /* stays for good */
    memcpy(name, arg, len);
    if (!at_id_valid(name) || find_volume(name)) {
        free(name);
        return 0;
    }

    volume_paths[nvolumes] = path + 1;
    volumes[nvolumes++]    = name;
    return 1;
}

/**
 * Reads an option, and exits if it is not valid.
 * @param a            the option
 * @param v            its value
 * @param docker_path  set by --docker
 * @param tls_dir      set by --tls
 */
static void read_option(const char *a, const char *v, const char **docker_path, const char **tls_dir) {
    /* The cluster, and this node in it. */
    if (strcmp(a, "--master") == 0 && nmasters < sizeof masters / sizeof *masters) {
        masters[nmasters++] = v;
        return;
    }
    if (strcmp(a, "--name") == 0 && at_id_valid(v)) {
        snprintf(node, sizeof node, "%s", v);
        return;
    }

    if (strcmp(a, "--tls") == 0) {
        *tls_dir = v;
        return;
    }
    if (strcmp(a, "--docker") == 0) {
        *docker_path = v;
        return;
    }

    /* What this node offers. */
    if (strcmp(a, "--cpu") == 0 && at_parse_cpu(v)) {
        total.cpu_milli = at_parse_cpu(v);
        return;
    }
    if (strcmp(a, "--memory") == 0 && at_parse_memory(v)) {
        total.memory = at_parse_memory(v);
        return;
    }

    if (strcmp(a, "--volume") == 0) {
        if (!add_volume(v)) {
            at_misuse(HELP, "\"%s\" is not a volume: it must be NAME=PATH, with each name once", v);
        }
        return;
    }

    /* Names and addresses. */
    if (strcmp(a, "--address") == 0 && is_ip(v)) {
        address = v;
        return;
    }
    if (strcmp(a, "--dns") == 0 && is_ip(v) && ndns < DNS_MAX) {
        dns[ndns++] = v;
        return;
    }

    if (strcmp(a, "--keep") == 0) {
        keep_ms = strtoull(v, NULL, 10) * 1000;
        return;
    }
    at_bad_option(HELP, options, a, v);
}

/**
 * Reads the arguments, and exits if they are not valid.
 * @param argc         number of arguments
 * @param argv         the arguments
 * @param docker_path  set by --docker
 * @param tls_dir      set by --tls
 */
static void parse_args(int argc, char **argv, const char **docker_path, const char **tls_dir) {
    for (int i = 1; i < argc; i += 2) {
        if (strcmp(argv[i], "--help") == 0) {
            usage();
        }
        if (i + 1 >= argc) {
            at_bad_option(HELP, options, argv[i], NULL);
        }
        read_option(argv[i], argv[i + 1], docker_path, tls_dir);
    }

    if (!nmasters) {
        masters[nmasters++] = "127.0.0.1:7400";
    }
}

/**
 * Runs the worker.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int at_worker_main(int argc, char **argv) {
    /* The node is named after the machine, unless --name says otherwise. */
    const char *docker_path = NULL, *tls_dir = NULL;
    char        host[256] = "";
    size_t      host_len  = sizeof host;
    uv_os_gethostname(host, &host_len);
    copy_id(node, host);
    parse_args(argc, argv, &docker_path, &tls_dir);

    net     = at_open_net(tls_dir);
    cluster = at_net_cluster(net);
    loop    = at_net_loop(net);
    docker  = at_docker_create(loop, docker_path);

    uv_signal_t sigint, sigterm;
    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    /* It begins by asking Docker about this machine. */
    uv_timer_init(loop, &poll_timer);
    uv_timer_init(loop, &start_timer);
    uv_timer_start(&start_timer, on_start, 0, 0);
    at_net_run(net);

    at_log("stopping; containers keep running");
    if (client) {
        at_client_stop(client);
    }
    at_docker_close(docker);
    uv_close((uv_handle_t *)&poll_timer, NULL);
    uv_close((uv_handle_t *)&start_timer, NULL);
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);

    at_net_destroy(net);
    at_client_free(client);
    at_docker_free(docker);
    while (tasks) {
        remove_task(tasks);
    }
    return at_install_status(exit_status);
}
