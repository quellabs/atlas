/* Getting a program from the other end of a connection, piece by piece, and
 * giving it. */
#ifndef ATLAS_FETCH_H
#define ATLAS_FETCH_H

#include "atlas/session.h"
#include "net/program.h"

/* One end of a connection: one of these, and the others NULL. A process
 * that is upgraded through the masters' API sends with a function. */
typedef struct {
    at_client *client;
    at_peer   *peer;
    void       (*send)(void *ctx, uint16_t type, const at_buf *b);
    void      *ctx;
} at_line;

void at_line_send(at_line line, uint16_t type, uint64_t request_id, const at_buf *b);
void at_line_answer(at_line line, uint16_t type, uint64_t request_id, const char *error);

typedef struct at_fetch at_fetch;

enum at_fetch_result {
    AT_FETCH_MORE,
    AT_FETCH_DONE,
    AT_FETCH_FAILED
};

at_fetch *at_fetch_start(const at_program *p, const char *path, at_line line);
int       at_fetch_got(at_fetch *t, const at_frame *f);
void      at_fetch_free(at_fetch *t);

uint32_t at_fetch_read(const at_piece *want, const at_program *p, const char *path, uint8_t *data);
int      at_fetch_give(const at_frame *f, const at_program *p, const char *path, at_line line);

#endif
