#include "upgrade/fetch.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct at_fetch {
    at_line  line;
    char    *path;
    FILE    *file;
    uint8_t  hash[AT_HASH];
    uint32_t size, offset; /* of the program; and how much of it is there */
    int      done;
};

/* ---- connections ---- */

/**
 * Sends a message.
 * @param line        where to
 * @param type        the message type
 * @param request_id  the request ID
 * @param b           the message
 */
void at_line_send(at_line line, uint16_t type, uint64_t request_id, const at_buf *b) {
    if (line.send) {
        line.send(line.ctx, type, b);
    } else if (line.peer) {
        at_peer_send(line.peer, type, request_id, b);
    } else {
        at_client_send(line.client, type, request_id, b);
    }
}

/**
 * Sends how something went.
 * @param line        where to
 * @param type        the message type
 * @param request_id  the request ID
 * @param error       what went wrong, or NULL
 */
void at_line_answer(at_line line, uint16_t type, uint64_t request_id, const char *error) {
    at_master_result m = { error == NULL, error ? error : "" };
    at_buf           b = { 0 };
    if (at_encode_master_result(&b, &m) == AT_OK) {
        at_line_send(line, type, request_id, &b);
    }
    at_buf_free(&b);
}

/* ---- getting ---- */

/**
 * Asks for the next piece.
 * @param t  the fetch
 */
static void ask(const at_fetch *t) {
    at_piece m = { .offset = t->offset };
    at_buf   b = { 0 };
    memcpy(m.hash, t->hash, AT_HASH);
    if (at_encode_piece(&b, &m) == AT_OK) {
        at_line_send(t->line, AT_MSG_PIECE_GET, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Starts getting a program.
 * @param p     the program
 * @param path  where to put it
 * @param line  who has it
 * @return      the fetch, or NULL if it cannot be put there
 */
at_fetch *at_fetch_start(const at_program *p, const char *path, at_line line) {
    FILE *file = fopen(path, "wb");
    if (!file) {
        return NULL;
    }

    at_fetch *t = at_xcalloc(1, sizeof *t);
    t->line     = line;
    t->file     = file;
    t->size     = p->size;
    t->path     = at_xcalloc(1, strlen(path) + 1);
    strcpy(t->path, path);
    memcpy(t->hash, p->hash, AT_HASH);

    ask(t);
    return t;
}

/**
 * Checks a program that has arrived.
 * @param t  the fetch
 * @return   an at_fetch_result
 */
static int complete(at_fetch *t) {
    at_program_file p;
    int             ok = fclose(t->file) == 0;
    t->file            = NULL;
    t->done            = ok && at_program_read(&p, t->path) && memcmp(p.info.hash, t->hash, AT_HASH) == 0;
    return t->done ? AT_FETCH_DONE : AT_FETCH_FAILED;
}

/**
 * Writes a piece of this program and asks for the next one, or checks the
 * program once it is all there.
 * @param t  the fetch
 * @param m  the piece
 * @return   an at_fetch_result
 */
static int write_piece(at_fetch *t, const at_piece *m) {
    /* Not the one we asked for: an answer to an earlier fetch. */
    if (m->offset != t->offset) {
        return AT_FETCH_MORE;
    }

    /* A piece that runs past the end of the program, or that cannot be
     * written, ends the fetch. */
    if (m->len > t->size - t->offset || fwrite(m->data, 1, m->len, t->file) != m->len) {
        return AT_FETCH_FAILED;
    }
    t->offset += m->len;
    if (t->offset == t->size) {
        return complete(t);
    }
    ask(t);
    return AT_FETCH_MORE;
}

/**
 * Handles a piece.
 * @param t  the fetch
 * @param f  the message
 * @return   an at_fetch_result
 */
int at_fetch_got(at_fetch *t, const at_frame *f) {
    at_arena arena  = { 0 };
    at_piece m      = { 0 };
    int      result = AT_FETCH_FAILED;

    /* Only a piece of this program, with something in it, counts. */
    if (at_decode_piece(&arena, f->data, f->len, &m) == AT_OK && m.len && memcmp(m.hash, t->hash, AT_HASH) == 0) {
        result = write_piece(t, &m);
    }
    at_arena_free(&arena);
    return result;
}

/**
 * Ends a fetch. What has arrived is removed, unless it is all there.
 * @param t  the fetch, or NULL
 */
void at_fetch_free(at_fetch *t) {
    if (!t) {
        return;
    }
    if (t->file) {
        fclose(t->file);
    }
    if (!t->done) {
        remove(t->path);
    }
    free(t->path);
    free(t);
}

/* ---- giving ---- */

/**
 * Reads a piece of a program, if it is one of that program.
 * @param want  which piece: the program's hash, and where it starts
 * @param p     the program
 * @param path  the program's file
 * @param data  set to the piece; room for AT_MAX_PIECE
 * @return      how long it is; 0 if there is none
 */
uint32_t at_fetch_read(const at_piece *want, const at_program *p, const char *path, uint8_t *data) {
    if (memcmp(want->hash, p->hash, AT_HASH) != 0 || want->offset >= p->size) {
        return 0;
    }

    /* Open the program only for a piece that lies within it. */
    FILE    *file = fopen(path, "rb");
    uint32_t len  = 0;
    if (file && fseek(file, (long)want->offset, SEEK_SET) == 0) {
        len = (uint32_t)fread(data, 1, AT_MAX_PIECE, file);
    }
    if (file) {
        fclose(file);
    }
    return len;
}

/**
 * Gives the other end a piece that it has asked for, if it is of this program.
 * @param f     its message
 * @param p     the program
 * @param path  the program's file
 * @param line  the connection
 * @return      nonzero if it was given
 */
int at_fetch_give(const at_frame *f, const at_program *p, const char *path, at_line line) {
    at_arena arena = { 0 };
    at_buf   b     = { 0 };
    at_piece m;
    uint8_t *data = at_xcalloc(1, AT_MAX_PIECE);

    m.len    = at_decode_piece(&arena, f->data, f->len, &m) == AT_OK ? at_fetch_read(&m, p, path, data) : 0;
    m.data   = data;
    int done = m.len && at_encode_piece(&b, &m) == AT_OK;
    if (done) {
        at_line_send(line, AT_MSG_PIECE, 0, &b);
    }

    free(data);
    at_buf_free(&b);
    at_arena_free(&arena);
    return done;
}
