#include "master/journal.h"
#include "atlas/msg.h"
#include "core/util.h"
#include "net/frame.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

/* A record is a frame (see frame.h) whose payload is
 *   u32 crc of the rest | u8 id length | id | data
 * The first record holds the protocol version, since the data is messages. */
#define RECORD_VERSION 1
#define MAX_PAYLOAD    (AT_FRAME_MAX_PAYLOAD + 1024u)

typedef struct {
    uint8_t *data;
    size_t   len, cap;
} bytes;

struct at_journal {
    uv_loop_t    *loop;
    uv_work_t     work;
    uv_file       file;
    at_journal_cb cb;
    void         *ctx;
    bytes         pending, writing;
    int           busy;
    int           error;
};

/**
 * Computes the checksum of a record.
 *
 * @param p     the bytes
 * @param n     how many
 * @param crc   the checksum so far, or 0
 * @param type  the record's type
 * @param num   the record's number
 * @return      the checksum
 */
static uint32_t crc32(const uint8_t *p, size_t n, uint32_t crc, uint16_t type, uint64_t num) {
    uint8_t head[10];
    for (int i = 0; i < 2; i++) {
        head[i] = (uint8_t)(type >> (8 * i));
    }
    for (int i = 0; i < 8; i++) {
        head[2 + i] = (uint8_t)(num >> (8 * i));
    }
    crc = ~crc;
    for (size_t i = 0; i < sizeof head + n; i++) {
        crc ^= i < sizeof head ? head[i] : p[i - sizeof head];
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

/**
 * Adds a record to the bytes to write.
 *
 * @param b  the bytes
 * @param r  the record
 */
static void encode(bytes *b, const at_record *r) {
    size_t idlen = strlen(r->id), payload = 5 + idlen + r->len, total = AT_FRAME_HEADER + payload;
    if (idlen > 255 || payload > MAX_PAYLOAD) {
        at_die("journal record too large");
    }
    if (b->len + total > b->cap) {
        b->cap  = (b->len + total) * 2;
        b->data = at_xrealloc(b->data, b->cap);
    }
    uint8_t *p = b->data + b->len;
    b->len += total;
    at_frame_write_header(p, r->type, r->num, payload);
    p += AT_FRAME_HEADER;
    p[4] = (uint8_t)idlen;
    memcpy(p + 5, r->id, idlen);
    if (r->len) {
        memcpy(p + 5 + idlen, r->data, r->len);
    }
    uint32_t crc = crc32(p + 4, payload - 4, 0, r->type, r->num);
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(crc >> (8 * (3 - i)));
    }
}

/**
 * Reads a record.
 *
 * @param f   the frame
 * @param r   set to the record
 * @param id  room for its ID
 * @return    nonzero, or 0 if the record is damaged
 */
static int decode(const at_frame *f, at_record *r, char id[256]) {
    if (f->flags || f->len < 5 || f->len < 5u + f->data[4]) {
        return 0;
    }
    uint32_t crc = (uint32_t)f->data[0] << 24 | (uint32_t)f->data[1] << 16 | (uint32_t)f->data[2] << 8 | f->data[3];
    if (crc != crc32(f->data + 4, f->len - 4, 0, f->type, f->request_id)) {
        return 0;
    }
    size_t idlen = f->data[4];
    memcpy(id, f->data + 5, idlen);
    id[idlen] = 0;
    r->type   = f->type;
    r->num    = f->request_id;
    r->id     = id;
    r->data   = f->data + 5 + idlen;
    r->len    = f->len - 5 - idlen;
    return 1;
}

/* ---- writing ---- */

/**
 * Writes bytes and waits until they are on disk. Only on a worker thread, or
 * before the loop runs.
 *
 * @param file  the file
 * @param b     the bytes
 * @return      0, or a negative libuv error
 */
static int write_sync(uv_file file, const bytes *b) {
    size_t  done = 0;
    uv_fs_t req;
    while (done < b->len) {
        uv_buf_t buf = uv_buf_init((char *)b->data + done, (unsigned)(b->len - done));
        int      n   = uv_fs_write(NULL, &req, file, &buf, 1, -1, NULL);
        uv_fs_req_cleanup(&req);
        if (n <= 0) {
            return n < 0 ? n : UV_EIO;
        }
        done += (size_t)n;
    }
    int r = uv_fs_fsync(NULL, &req, file, NULL);
    uv_fs_req_cleanup(&req);
    return r;
}

static void flush(at_journal *j);

/**
 * Writes the batch, on a worker thread.
 *
 * @param w  the work request
 */
static void on_work(uv_work_t *w) {
    at_journal *j = w->data;
    j->error      = write_sync(j->file, &j->writing);
}

/**
 * Reports a record that is now on disk.
 *
 * @param f    the frame
 * @param ctx  the journal
 * @return     0, to continue
 */
static int on_committed(const at_frame *f, void *ctx) {
    at_journal *j = ctx;
    at_record   r;
    char        id[256];
    if (!decode(f, &r, id)) {
        at_die("journal record damaged in memory");
    }
    j->cb(&r, j->ctx);
    return 0;
}

/**
 * Called when a batch is on disk: reports its records, then writes what was
 * added meanwhile. A failed write ends the program, since continuing would
 * mean promising things we cannot remember.
 *
 * @param w       the work request
 * @param status  negative if it was not written
 */
static void on_work_done(uv_work_t *w, int status) {
    at_journal *j = w->data;
    if (status == 0) {
        status = j->error;
    }
    /* Continuing would mean promising things we cannot remember. */
    if (status < 0) {
        at_die("cannot write the journal: %s", uv_strerror(status));
    }
    at_parser p = { 0 };
    p.max       = MAX_PAYLOAD;
    if (at_parser_feed(&p, j->writing.data, j->writing.len, on_committed, j) != AT_PARSE_OK || p.len) {
        at_die("journal records damaged in memory");
    }
    at_parser_free(&p);
    j->writing.len = 0;
    j->busy        = 0;
    flush(j); /* what was appended meanwhile */
}

/**
 * Starts writing what is pending, unless a write is already in progress.
 *
 * @param j  the journal
 */
static void flush(at_journal *j) {
    if (j->busy || !j->pending.len) {
        return;
    }
    bytes b      = j->writing;
    j->writing   = j->pending;
    j->pending   = b;
    j->busy      = 1;
    j->work.data = j;
    if (uv_queue_work(j->loop, &j->work, on_work, on_work_done) != 0) {
        at_die("cannot write the journal");
    }
}

/**
 * Adds a record. It is copied; the callback runs later, on the loop thread.
 * Records added meanwhile share one disk sync. A disk error exits the
 * program.
 *
 * @param j  the journal
 * @param r  the record
 */
void at_journal_append(at_journal *j, const at_record *r) {
    encode(&j->pending, r);
    flush(j);
}

/* ---- opening ---- */

typedef struct {
    at_journal *j;
    size_t      valid; /* bytes of undamaged records */
    int         started;
} replay;

/**
 * Reports a record read at startup.
 *
 * @param f    the frame
 * @param ctx  the replay
 * @return     0 to continue, or 1 if the record is damaged
 */
static int on_replayed(const at_frame *f, void *ctx) {
    replay   *rp = ctx;
    at_record r;
    char      id[256];
    if (!decode(f, &r, id)) {
        return 1;
    }
    if (!rp->started) {
        if (r.type != RECORD_VERSION || r.num != AT_PROTOCOL_VERSION) {
            at_die("the journal was written by another version of Atlas");
        }
        rp->started = 1;
    } else {
        rp->j->cb(&r, rp->j->ctx);
    }
    rp->valid += AT_FRAME_HEADER + f->len;
    return 0;
}

/**
 * Reads a whole file. A file that cannot be opened counts as empty: opening
 * it for writing reports any real problem.
 *
 * @param path  the file
 * @param b     set to its contents
 */
static void read_file(const char *path, bytes *b) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return; /* opening it for writing reports any real problem */
    }
    for (;;) {
        if (b->cap - b->len < 65536) {
            b->cap  = b->cap ? b->cap * 2 : 1 << 17;
            b->data = at_xrealloc(b->data, b->cap);
        }
        size_t want = b->cap - b->len, n = fread(b->data + b->len, 1, want, f);
        b->len += n;
        if (n < want) {
            break; /* the end, or an error */
        }
    }
    if (ferror(f)) {
        at_die("cannot read %s", path);
    }
    fclose(f);
}

/**
 * Opens a journal, creating it if needed, and replays what is in it: the
 * callback runs for each record before this returns. Exits the program if the
 * journal cannot be used.
 *
 * @param loop  the event loop
 * @param path  the file
 * @param cb    called for each committed record, in order
 * @param ctx   passed to cb
 * @return      the journal
 */
at_journal *at_journal_open(uv_loop_t *loop, const char *path, at_journal_cb cb, void *ctx) {
    at_journal *j = at_xcalloc(1, sizeof *j);
    j->loop       = loop;
    j->cb         = cb;
    j->ctx        = ctx;

    bytes old = { 0 };
    read_file(path, &old);
    replay    rp = { j, 0, 0 };
    at_parser p  = { 0 };
    p.max        = MAX_PAYLOAD;
    at_parser_feed(&p, old.data, old.len, on_replayed, &rp);
    at_parser_free(&p);

    uv_fs_t req;
    if (rp.valid < old.len) {
        /* Normal after a crash: the last write was cut short, and was never
         * acted on. Keep a copy in case it is something worse. */
        char copy[1024];
        snprintf(copy, sizeof copy, "%s.damaged", path);
        int r = uv_fs_copyfile(NULL, &req, path, copy, 0, NULL);
        uv_fs_req_cleanup(&req);
        if (r < 0) {
            at_die("the journal is damaged, and copying it to %s failed: %s", copy, uv_strerror(r));
        }
        at_log("warning: dropping %zu damaged bytes at the end of the journal; the original is in %s",
               old.len - rp.valid, copy);
    }

    j->file = uv_fs_open(NULL, &req, path, UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_APPEND, 0600, NULL);
    uv_fs_req_cleanup(&req);
    if (j->file < 0) {
        at_die("cannot open %s: %s", path, uv_strerror(j->file));
    }
    if (rp.valid < old.len) {
        /* Not through j->file: on Windows, an append-only handle cannot truncate. */
        uv_file t = uv_fs_open(NULL, &req, path, UV_FS_O_RDWR, 0600, NULL);
        uv_fs_req_cleanup(&req);
        int r = t < 0 ? t : uv_fs_ftruncate(NULL, &req, t, (int64_t)rp.valid, NULL);
        if (t >= 0) {
            uv_fs_req_cleanup(&req);
            uv_fs_close(NULL, &req, t, NULL);
            uv_fs_req_cleanup(&req);
        }
        if (r < 0) {
            at_die("cannot repair %s: %s", path, uv_strerror(r));
        }
    }
    free(old.data);

    if (!rp.started) {
        bytes     b = { 0 };
        at_record v = { RECORD_VERSION, AT_PROTOCOL_VERSION, "", NULL, 0 };
        encode(&b, &v);
        int r = write_sync(j->file, &b);
        if (r < 0) {
            at_die("cannot write %s: %s", path, uv_strerror(r));
        }
        free(b.data);
    }
    return j;
}

/**
 * Commits what is pending, running the loop until that is done, and closes
 * the journal.
 *
 * @param j  the journal
 */
void at_journal_close(at_journal *j) {
    while (j->busy) {
        uv_run(j->loop, UV_RUN_ONCE);
    }
    uv_fs_t req;
    uv_fs_close(NULL, &req, j->file, NULL);
    uv_fs_req_cleanup(&req);
    free(j->pending.data);
    free(j->writing.data);
    free(j);
}
