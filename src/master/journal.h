/* The master's durable log. Every change to the cluster state is a record here
 * first, and takes effect only once it is on disk. Raft will replace this; the
 * append-then-commit shape is the same. */
#ifndef ATLAS_JOURNAL_H
#define ATLAS_JOURNAL_H

#include <stddef.h>
#include <stdint.h>

struct uv_loop_s;
typedef struct at_journal at_journal;

typedef struct {
    uint16_t       type; /* 2 or higher */
    uint64_t       num;
    const char    *id; /* at most 255 bytes */
    const uint8_t *data;
    size_t         len;
} at_record;

/* Called for each committed record, in order. */
typedef void (*at_journal_cb)(const at_record *r, void *ctx);

at_journal *at_journal_open(struct uv_loop_s *loop, const char *path, at_journal_cb cb, void *ctx);
void        at_journal_append(at_journal *j, const at_record *r);
void        at_journal_close(at_journal *j);

#endif
