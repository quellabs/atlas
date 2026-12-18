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
 * Called with the output of a container, or why there is none.
 * @param data   the output
 * @param len    its length
 * @param error  what went wrong, or NULL
 * @param ctx    the ID of the master's request
 */
static void on_logs(const char *data, size_t len, const char *error, void *ctx) {
    uint64_t id = (uint64_t)(uintptr_t)ctx;
    if (error) {
        send_log(id, 0, error, strlen(error));
        return;
    }
    send_log(id, 1, data, len);
}

/**
 * Asks the container system for the output of a task, or tells the master
 * that there is none.
 * @param id  the ID of the master's request
 * @param m   the request
 */
static void ask_logs(uint64_t id, const at_log_request *m) {
    static const char     gone[] = "its container has been removed";
    const at_worker_task *t      = at_tasks_find(m->task.owner, m->task.id);
    if (!t) {
        send_log(id, 0, gone, sizeof gone - 1);
        return;
    }
    at_runtime_get()->logs(at_tasks_container(t), m->lines, on_logs, (void *)(uintptr_t)id);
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
