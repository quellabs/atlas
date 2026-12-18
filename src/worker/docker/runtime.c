#include "worker/docker/runtime.h"

#include "atlas/state.h"
#include "cli/config.h"
#include "core/util.h"
#include "worker/docker/container.h"
#include "worker/docker/docker.h"
#include "worker/docker/login.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define PULL_MS (30 * 60 * 1000)

static at_docker *docker;

/* A call to Docker that is under way: whom to tell, and how. */
typedef struct {
    at_runtime_done    done;
    at_runtime_info_cb info;
    at_runtime_list_cb list;
    at_runtime_end_cb  end;
    at_runtime_logs_cb logs;
    void              *ctx;
} call;

/**
 * Remembers whom to tell about a call.
 * @param ctx  passed to the callback
 * @return     the call, freed by whoever answers it
 */
static call *make_call(void *ctx) {
    call *c = at_xcalloc(1, sizeof *c);
    c->ctx  = ctx;
    return c;
}

/**
 * Tells the outcome of a call that needs no more than that, and frees it.
 * @param c       the call
 * @param ok      nonzero if Docker did it
 * @param status  Docker's HTTP status, or 0 if it could not be reached
 * @param body    Docker's response
 * @param len     its length
 */
static void answer(call *c, int ok, int status, const char *body, size_t len) {
    char error[512] = "";
    if (!ok) {
        at_docker_error(status, body, len, error, sizeof error);
    }
    c->done(ok ? AT_RUNTIME_OK : AT_RUNTIME_FAILED, error, c->ctx);
    free(c);
}

/**
 * Asks Docker something about one container.
 * @param method     such as "POST"
 * @param container  its ID or name
 * @param suffix     what follows it in the path, such as "/start"
 * @param timeout    how long it may take, in milliseconds
 * @param cb         called with Docker's answer
 * @param c          the call
 */
static void ask_about(const char *method, const char *container, const char *suffix, uint32_t timeout, at_docker_cb cb, call *c) {
    char path[AT_RUNTIME_ID_MAX + AT_ID_MAX * 4 + 64];
    snprintf(path, sizeof path, "/containers/%s%s", container, suffix);
    at_docker_request(docker, method, path, NULL, timeout, 0, cb, c);
}

/* ---- the machine ---- */

/**
 * Called with what Docker knows about this machine.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_info(int status, const char *body, size_t len, void *ctx) {
    call           *c    = ctx;
    yyjson_doc     *doc  = status == 200 ? yyjson_read(body, len, 0) : NULL;
    yyjson_val     *root = yyjson_doc_get_root(doc);
    at_runtime_info info = { 0 };
    const char     *os = yyjson_get_str(yyjson_obj_get(root, "OSType")), *arch = yyjson_get_str(yyjson_obj_get(root, "Architecture"));
    info.cpu_milli = (uint32_t)yyjson_get_uint(yyjson_obj_get(root, "NCPU")) * 1000;
    info.memory    = yyjson_get_uint(yyjson_obj_get(root, "MemTotal"));

    /* The worker turns them into IDs. */
    snprintf(info.os, sizeof info.os, "%s", os ? os : "");
    snprintf(info.arch, sizeof info.arch, "%s", arch ? arch : "");

    /* Docker Desktop creates a volume's directory that does not exist, where
     * Docker Engine refuses. Its /info says which it is, on every operating
     * system that it runs on. */
    const char *system = yyjson_get_str(yyjson_obj_get(root, "OperatingSystem"));
    info.makes_paths   = system && strcmp(system, "Docker Desktop") == 0;
    c->info(info.cpu_milli && info.memory ? &info : NULL, c->ctx);
    yyjson_doc_free(doc);
    free(c);
}

/**
 * Asks Docker what this machine has.
 * @param cb   called with it
 * @param ctx  passed to it
 */
static void docker_info(at_runtime_info_cb cb, void *ctx) {
    call *c = make_call(ctx);
    c->info = cb;
    at_docker_request(docker, "GET", "/info", NULL, AT_RUNTIME_MS, 0, on_info, c);
}

/* ---- the containers ---- */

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
static uint8_t health(yyjson_val *container) {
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
 * Called with Docker's list of containers: hands it on as the worker wants
 * it. An ID that is not one that Docker gives is left out, as it would go
 * into a request's path.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_list(int status, const char *body, size_t len, void *ctx) {
    call                 *c    = ctx;
    yyjson_doc           *doc  = status == 200 ? yyjson_read(body, len, 0) : NULL;
    yyjson_val           *root = yyjson_doc_get_root(doc);
    size_t                n    = yyjson_is_arr(root) ? yyjson_arr_size(root) : 0;
    at_runtime_container *all  = at_xcalloc(n + 1, sizeof *all);

    size_t      i, max;
    yyjson_val *v;
    yyjson_arr_foreach(root, i, max, v) {
        const char *id = yyjson_get_str(yyjson_obj_get(v, "Id"));
        all[i]         = (at_runtime_container){ at_container_id_valid(id) ? id : NULL, label(v, "atlas.owner"), label(v, "atlas.task"), label(v, "atlas.record"),
                                                 (uint8_t)at_container_state(yyjson_get_str(yyjson_obj_get(v, "State"))), health(v) };
    }

    c->list(all, n, yyjson_is_arr(root), c->ctx);
    free(all);
    yyjson_doc_free(doc);
    free(c);
}

/**
 * Asks Docker for the containers of this node, by their labels.
 * @param cluster  this node's cluster
 * @param node     this node
 * @param cb       called with them
 * @param ctx      passed to it
 */
static void docker_list(const char *cluster, const char *node, at_runtime_list_cb cb, void *ctx) {
    char  filter[256], path[1024];
    call *c = make_call(ctx);
    c->list = cb;
    snprintf(filter, sizeof filter, "{\"label\":[\"atlas.cluster=%s\",\"atlas.node=%s\"]}", cluster, node);

    char *encoded = at_docker_encode(filter);
    snprintf(path, sizeof path, "/containers/json?all=1&filters=%s", encoded);
    free(encoded);
    at_docker_request(docker, "GET", path, NULL, AT_RUNTIME_MS, 0, on_list, c);
}

/**
 * Called when Docker has created a container, or could not: 409 says that it
 * exists already, and 404 that the image is missing.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_created(int status, const char *body, size_t len, void *ctx) {
    call *c = ctx;
    if (status == 404) {
        c->done(AT_RUNTIME_NO_IMAGE, "", c->ctx);
        free(c);
        return;
    }
    answer(c, status == 201 || status == 409, status, body, len);
}

/**
 * Creates a container.
 * @param s    what it is to be
 * @param cb   called when it is done
 * @param ctx  passed to it
 */
static void docker_create(const at_runtime_spec *s, at_runtime_done cb, void *ctx) {
    char *json = at_docker_container_json(s);
    if (!json) {
        cb(AT_RUNTIME_FAILED, "the task contains text that is not UTF-8", ctx);
        return;
    }

    char  path[AT_RUNTIME_ID_MAX + AT_ID_MAX * 4 + 64];
    call *c = make_call(ctx);
    c->done = cb;
    snprintf(path, sizeof path, "/containers/create?name=%s", s->name);
    at_docker_request(docker, "POST", path, json, AT_RUNTIME_MS, 0, on_created, c);
    free(json);
}

/**
 * Called when Docker has started a container: 304 says that it ran already.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_started(int status, const char *body, size_t len, void *ctx) {
    answer(ctx, status == 204 || status == 304, status, body, len);
}

/**
 * Starts a container.
 * @param container  its ID or name
 * @param cb         called when it is done
 * @param ctx        passed to it
 */
static void docker_start(const char *container, at_runtime_done cb, void *ctx) {
    call *c = make_call(ctx);
    c->done = cb;
    ask_about("POST", container, "/start", AT_RUNTIME_MS, on_started, c);
}

/**
 * Called with the details of a container: tells how it ended, if it has.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_inspected(int status, const char *body, size_t len, void *ctx) {
    call          *c     = ctx;
    yyjson_doc    *doc   = status == 200 ? yyjson_read(body, len, 0) : NULL;
    yyjson_val    *state = yyjson_obj_get(yyjson_doc_get_root(doc), "State");
    at_runtime_end end   = { AT_CONTAINER_RUNNING, 0, 0 };

    /* One that is being removed has been killed for that. */
    if (at_container_state(yyjson_get_str(yyjson_obj_get(state, "Status"))) == AT_CONTAINER_REMOVING) {
        end.state = AT_CONTAINER_REMOVING;
    } else if (!yyjson_get_bool(yyjson_obj_get(state, "Running"))) {
        end = (at_runtime_end){ AT_CONTAINER_STOPPED, (int32_t)yyjson_get_int(yyjson_obj_get(state, "ExitCode")), yyjson_get_bool(yyjson_obj_get(state, "OOMKilled")) };
    }

    c->end(state ? &end : NULL, c->ctx);
    yyjson_doc_free(doc);
    free(c);
}

/**
 * Asks Docker how a container ended.
 * @param container  its ID or name
 * @param cb         called with it
 * @param ctx        passed to it
 */
static void docker_inspect(const char *container, at_runtime_end_cb cb, void *ctx) {
    call *c = make_call(ctx);
    c->end  = cb;
    ask_about("GET", container, "/json", AT_RUNTIME_MS, on_inspected, c);
}

/**
 * Called when Docker has tried to stop a container.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_stopped(int status, const char *body, size_t len, void *ctx) {
    answer(ctx, status == 204 || status == 304, status, body, len);
}

/**
 * Stops a container. Docker waits as long as the container's StopTimeout
 * says before it kills it.
 * @param container  its ID or name
 * @param cb         called when it is done
 * @param ctx        passed to it
 */
static void docker_stop(const char *container, at_runtime_done cb, void *ctx) {
    call *c = make_call(ctx);
    c->done = cb;
    ask_about("POST", container, "/stop", AT_MAX_STOP_MS + 30000, on_stopped, c);
}

/**
 * Called when Docker has removed a container: 404 says that it was gone.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_removed(int status, const char *body, size_t len, void *ctx) {
    answer(ctx, status == 204 || status == 404, status, body, len);
}

/**
 * Removes a container, with its anonymous volumes.
 * @param container  its ID or name
 * @param force      nonzero to remove one that runs, too
 * @param cb         called when it is done
 * @param ctx        passed to it
 */
static void docker_remove(const char *container, int force, at_runtime_done cb, void *ctx) {
    call *c = make_call(ctx);
    c->done = cb;
    ask_about("DELETE", container, force ? "?force=1&v=1" : "?v=1", AT_RUNTIME_MS, on_removed, c);
}

/* ---- output ---- */

/**
 * Called with the output of a container. Docker sends it in pieces, each after
 * eight bytes: which of the two streams it is from, three zeroes, its length.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_logs(int status, const char *body, size_t len, void *ctx) {
    call *c = ctx;
    if (status != 200) {
        char error[512];
        at_docker_error(status, body, len, error, sizeof error);
        c->logs(NULL, 0, error, c->ctx);
        free(c);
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
    c->logs(out, n, NULL, c->ctx);
    free(out);
    free(c);
}

/**
 * Asks Docker for the last lines of a container's output.
 * @param container  its ID or name
 * @param lines      how many
 * @param cb         called with them
 * @param ctx        passed to it
 */
static void docker_logs(const char *container, uint32_t lines, at_runtime_logs_cb cb, void *ctx) {
    char  suffix[64];
    call *c = make_call(ctx);
    c->logs = cb;
    snprintf(suffix, sizeof suffix, "/logs?stdout=1&stderr=1&tail=%u", (unsigned)lines);
    ask_about("GET", container, suffix, AT_RUNTIME_MS, on_logs, c);
}

/* ---- images ---- */

/**
 * Finds what went wrong in a pull. Progress arrives as one JSON object per
 * line; a failure is one of them.
 * @param body   Docker's response
 * @param len    its length
 * @param error  set to what went wrong, or ""
 * @param size   room in error
 */
static void pull_error(const char *body, size_t len, char *error, size_t size) {
    *error = '\0';
    for (const char *line = body, *end; line < body + len && !*error; line = end + 1) {
        end = memchr(line, '\n', (size_t)(body + len - line));
        if (!end) {
            end = body + len;
        }

        yyjson_doc *doc = yyjson_read(line, (size_t)(end - line), 0);
        const char *e   = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "error"));
        if (e) {
            snprintf(error, size, "cannot pull the image: %s", e);
        }
        yyjson_doc_free(doc);
    }
}

/**
 * Called when a pull has ended.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_pulled(int status, const char *body, size_t len, void *ctx) {
    call *c = ctx;
    char  error[400];
    if (status != 200) {
        answer(c, 0, status, body, len);
        return;
    }

    pull_error(body, len, error, sizeof error);
    c->done(*error ? AT_RUNTIME_FAILED : AT_RUNTIME_OK, error, c->ctx);
    free(c);
}

/**
 * Downloads an image.
 * @param image  its reference
 * @param login  the login for its registry, or NULL
 * @param cb     called when it is done
 * @param ctx    passed to it
 */
static void docker_pull(const char *image, const at_login *login, at_runtime_done cb, void *ctx) {
    const char *slash = strrchr(image, '/');
    call       *c     = make_call(ctx);
    c->done           = cb;

    /* Without a tag, Docker would pull every tag there is. */
    int    tagged = strchr(slash ? slash : image, ':') || strchr(image, '@');
    char  *name   = at_docker_encode(image);
    size_t cap    = strlen(name) + 64;
    char  *path   = at_xcalloc(1, cap);
    snprintf(path, cap, "/images/create?fromImage=%s%s", name, tagged ? "" : "&tag=latest");

    char *header = login ? at_login_header(login) : NULL;
    at_docker_pull(docker, path, header, PULL_MS, on_pulled, c);
    free(header);
    free(path);
    free(name);
}

/**
 * Called when Docker has tried a login.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the call
 */
static void on_login_checked(int status, const char *body, size_t len, void *ctx) {
    answer(ctx, status == 200 || status == 204, status, body, len);
}

/**
 * Asks Docker whether a login works.
 * @param login  the login
 * @param cb     called with the outcome
 * @param ctx    passed to it
 */
static void docker_check_login(const at_login *login, at_runtime_done cb, void *ctx) {
    char *json = at_login_json(login);
    if (!json) {
        cb(AT_RUNTIME_FAILED, "the login contains text that is not UTF-8", ctx);
        return;
    }

    call *c = make_call(ctx);
    c->done = cb;
    at_docker_request(docker, "POST", "/auth", json, AT_RUNTIME_MS, 0, on_login_checked, c);
    free(json);
}

/* ---- the system ---- */

/**
 * Prepares to talk to Docker, at the socket or named pipe that the worker's
 * "docker" setting names, or else the usual one.
 * @param loop   the loop
 * @param error  not used: this cannot fail
 * @param size   room in error
 * @return       nonzero
 */
static int docker_open(struct uv_loop_s *loop, char *error, size_t size) {
    (void)error;
    (void)size;
    docker = at_docker_create(loop, at_config_text("docker"));
    return 1;
}

/**
 * Stops the calls that are under way, once the loop has ended.
 */
static void docker_close(void) {
    at_docker_close(docker);
}

/**
 * Frees what talks to Docker.
 */
static void docker_free(void) {
    at_docker_free(docker);
    docker = NULL;
}

/**
 * Tells what Docker provides.
 * @return  its operations
 */
const at_runtime *at_docker_runtime(void) {
    static const at_runtime r = { "docker", docker_open, docker_close, docker_free, docker_info, docker_list, docker_create, docker_start,
                                  docker_inspect, docker_stop, docker_remove, docker_logs, docker_pull, docker_check_login };
    return &r;
}
