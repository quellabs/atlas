#include "worker/tasks/output.h"

#include "core/util.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
        at_client_send(at_worker_client(), AT_MSG_LOG, id, &b);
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
        at_docker_error(status, body, len, error, sizeof error);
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
    static const char     gone[] = "its container has been removed";
    const at_worker_task *t      = at_tasks_find(m->task.owner, m->task.id);
    if (!t) {
        send_log(id, 0, gone, sizeof gone - 1);
        return;
    }

    char path[AT_TASK_NAME_MAX + 96];
    snprintf(path, sizeof path, "/containers/%s/logs?stdout=1&stderr=1&tail=%u", at_tasks_container(t), (unsigned)m->lines);
    at_docker_request(at_worker_docker(), "GET", path, NULL, AT_DOCKER_MS, 0, on_logs, (void *)(uintptr_t)id);
}

/**
 * Handles the master's request for the output of a task.
 * @param f  the message
 */
void at_output_message(const at_frame *f) {
    at_arena       arena = { 0 };
    at_log_request m;
    if (at_decode_log_request(&arena, f->data, f->len, &m) == AT_OK) {
        ask_logs(f->request_id, &m);
    }
    at_arena_free(&arena);
}
