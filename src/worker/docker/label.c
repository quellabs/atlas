#include "worker/docker/label.h"
#include "core/util.h"
#include "net/proof.h"

#include <stdlib.h>
#include <string.h>

/* What the text starts with: the version of what comes after it. A container whose label has
 * another version does not say what it is: after a recovery its node is unverified. */
#define VERSION "2:"

/**
 * Describes a task as text, with its proof.
 * @param p  the task, as the master sent it, with its proof
 * @return   the text, to be freed
 */
char *at_label_write(const at_task_proof *p) {
    at_task_proof plain = *p;
    at_task_strip(&plain.start);

    at_buf b = { 0 };
    if (at_encode_task_proof(&b, &plain) != AT_OK) {
        at_die("cannot describe task %s/%s", p->start.owner, p->start.task.id);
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
 * @param text   the text, or NULL
 * @param owner  the manager that owns the task
 * @param id     the task's ID
 * @param out    set to the task, as an encoded at_task_proof; to be freed
 * @return       nonzero if the text is valid
 */
int at_label_read(const char *text, const char *owner, const char *id, at_buf *out) {
    size_t head = strlen(VERSION);
    if (!text || strncmp(text, VERSION, head) != 0 || strlen(text) == head) {
        return 0;
    }

    /* The rest is the encoded task in hex, which has to be about this task. */
    size_t   len  = strlen(text + head) / 2;
    uint8_t *data = at_xcalloc(len + 1, 1);
    int      ok   = at_from_hex(data, len, text + head);
    if (ok) {
        at_arena      arena = { 0 };
        at_task_proof m;
        ok = at_decode_task_proof(&arena, data, len, &m) == AT_OK && strcmp(m.start.owner, owner) == 0 && strcmp(m.start.task.id, id) == 0;
        at_arena_free(&arena);
    }

    if (ok) {
        out->len = 0;
        at_buf_add(out, data, len);
    }
    free(data);
    return ok;
}
