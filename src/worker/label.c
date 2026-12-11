#include "worker/label.h"
#include "core/util.h"

#include <stdlib.h>
#include <string.h>

/* What the text starts with: the version of what comes after it. Containers outlive upgrades, so
 * a program that changes how a task is encoded has to raise this, and to keep reading the older. */
#define VERSION "1:"

/**
 * Describes a task as text.
 *
 * @param owner  the manager that owns the task
 * @param task   the task
 * @return       the text, to be freed
 */
char *at_label_write(const char *owner, const at_task *task) {
    at_task_start start = { owner, *task };
    start.task.nargs = start.task.nenv = start.task.ncheck = 0;
    start.task.check_ms = start.task.grace_ms = 0;

    at_buf b = { 0 };
    if (at_encode_task_start(&b, &start) != AT_OK) {
        at_die("cannot describe task %s/%s", owner, task->id);
    }

    size_t head = strlen(VERSION);
    char  *text = at_xcalloc(1, head + 2 * b.len + 1);
    memcpy(text, VERSION, head);
    at_to_hex(text + head, b.data, b.len);
    at_buf_free(&b);
    return text;
}

/**
 * Reads such a text. It is only valid if it is about the task that it should
 * be about.
 *
 * @param text   the text, or NULL
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @param out    set to the task, as an encoded at_task_start; to be freed
 * @return       nonzero if the text is valid
 */
int at_label_read(const char *text, const char *owner, const char *id, at_buf *out) {
    size_t head = strlen(VERSION);
    if (!text || strncmp(text, VERSION, head) != 0 || strlen(text) == head) {
        return 0;
    }

    size_t   len  = strlen(text + head) / 2;
    uint8_t *data = at_xcalloc(len + 1, 1);
    int      ok   = at_from_hex(data, len, text + head);
    if (ok) {
        at_arena      arena = { 0 };
        at_task_start m;
        ok = at_decode_task_start(&arena, data, len, &m) == AT_OK && strcmp(m.owner, owner) == 0 && strcmp(m.task.id, id) == 0;
        at_arena_free(&arena);
    }
    if (ok) {
        out->len = 0;
        at_buf_add(out, data, len);
    }
    free(data);
    return ok;
}
