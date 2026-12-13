#include "worker/tasks/pull.h"

#include "core/util.h"
#include "worker/docker/login.h"
#include "worker/tasks/launch.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define PULL_MS (30 * 60 * 1000)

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
 * Called when a pull has ended: creates the container, unless it failed.
 * @param status  the HTTP status, or 0 if Docker could not be reached
 * @param body    Docker's response
 * @param len     its length
 * @param ctx     the task
 */
static void on_pulled(int status, const char *body, size_t len, void *ctx) {
    at_worker_task *t = ctx;
    char            error[400];
    if (at_launch_stop_wanted(t)) {
        return;
    }
    if (status != 200) {
        at_launch_fail_docker(t, status, body, len);
        return;
    }

    pull_error(body, len, error, sizeof error);
    if (*error) {
        at_launch_fail(t, error);
        return;
    }
    t->pulled = 1;
    at_launch_create(t);
}

/**
 * Pulls a task's image.
 * @param t      the task
 * @param login  the login for its registry, or NULL
 */
static void pull(at_worker_task *t, const at_login *login) {
    const char *image = t->spec.image, *slash = strrchr(image, '/');

    /* Without a tag, Docker would pull every tag there is. */
    int    tagged = strchr(slash ? slash : image, ':') || strchr(image, '@');
    char  *name   = at_docker_encode(image);
    size_t cap    = strlen(name) + 64;
    char  *path   = at_xcalloc(1, cap);
    snprintf(path, cap, "/images/create?fromImage=%s%s", name, tagged ? "" : "&tag=latest");

    char *header = login ? at_login_header(login) : NULL;
    at_log("pulling %s%s%s", image, login ? ", logged in as " : "", login ? login->username : "");
    at_docker_pull(at_worker_docker(), path, header, PULL_MS, on_pulled, t);
    free(header);
    free(path);
    free(name);
}

/**
 * Asks the master for the login that the image of a task takes. If we are
 * disconnected, we ask again once we are back.
 * @param t  the task
 */
void at_pull_ask_login(at_worker_task *t) {
    static uint64_t last;
    at_task_ref     ref = { t->owner, t->id };
    at_buf          b   = { 0 };
    t->login_id         = ++last;
    if (at_encode_task_ref(&b, &ref) == AT_OK) {
        at_client_send(at_worker_client(), AT_MSG_LOGIN_GET, t->login_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Asks again for the logins that tasks wait for, after a reconnect.
 */
void at_pull_ask_again(void) {
    for (at_worker_task *t = at_tasks_first(); t; t = t->next) {
        if (!t->login_id) {
            continue;
        }
        at_pull_ask_login(t);
    }
}

/**
 * Handles the master's answer with a login: pulls the image.
 * @param f  the message
 */
void at_pull_login(const at_frame *f) {
    at_arena        arena = { 0 };
    at_login        m;
    at_worker_task *t = at_tasks_first();

    /* The task that asked for it, with the ID of this answer. */
    while (t && (!t->login_id || t->login_id != f->request_id)) {
        t = t->next;
    }
    if (t && at_decode_login(&arena, f->data, f->len, &m) == AT_OK) {
        t->login_id = 0;
        if (!at_launch_stop_wanted(t)) {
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
        at_docker_error(status, body, len, error, sizeof error);
    }

    at_master_result m = { !*error, error };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_client_send(at_worker_client(), AT_MSG_LOGIN_CHECKED, (uint64_t)(uintptr_t)ctx, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the master's question whether a login works.
 * @param f  the message
 */
void at_pull_check_login(const at_frame *f) {
    at_arena arena = { 0 };
    at_login m;
    char    *json = at_decode_login(&arena, f->data, f->len, &m) == AT_OK ? at_login_json(&m) : NULL;
    if (json) {
        at_docker_request(at_worker_docker(), "POST", "/auth", json, AT_DOCKER_MS, 0, on_login_checked, (void *)(uintptr_t)f->request_id);
    }
    free(json);
    at_arena_free(&arena);
}
