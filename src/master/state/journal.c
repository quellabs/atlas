#include "master/state/journal.h"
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
 * The first record holds the version. */
#define RECORD_VERSION 1
#define FILE_VERSION   6 /* of the file only: what is in the records has AT_STATE_VERSION */
#define MAX_PAYLOAD    (AT_FRAME_MAX_PAYLOAD + 1024u)

typedef struct {
    uint8_t *data;
    size_t   len, cap;
} bytes;

struct at_journal {
    uv_loop_t         *loop;
    uv_work_t          work;
    uv_file            file;
    char              *path;
    char              *new_path; /* what replaces it is written here first */
    at_journal_options options;
    bytes              pending, writing;
    int                busy;
    int                error;
    uint64_t           appended;   /* the number of the last record */
    uint64_t           writing_to; /* that of the last one being written */
    int                replace;    /* the file has to be replaced */
    int                replacing;  /* it is being replaced, which must not fail */
    size_t             size;       /* of the file */
    size_t             limit;      /* compact it when it reaches this size */
};

/**
 * Copies text.
 * @param a  the text
 * @param b  more text, to add to the copy
 * @return   the copy, to be freed
 */
static char *copy_text(const char *a, const char *b) {
    size_t size = strlen(a) + strlen(b) + 1;
    char  *s    = at_xcalloc(1, size);
    snprintf(s, size, "%s%s", a, b);
    return s;
}

/**
 * Computes the checksum of a record.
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

    /* CRC-32 (IEEE 802.3, reflected) over the head, then the bytes. */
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

    /* The checksum goes first, but covers what comes after it. */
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

    /* The frame's request ID carries the record's number. */
    r->type = f->type;
    r->num  = f->request_id;
    r->id   = id;
    r->data = f->data + 5 + idlen;
    r->len  = f->len - 5 - idlen;
    return 1;
}

/* ---- files ---- */

/**
 * Opens a file.
 * @param path   the file
 * @param flags  how to open it
 * @return       the file, or a negative libuv error
 */
static int file_open(const char *path, int flags) {
    uv_fs_t req;
    int     r = uv_fs_open(NULL, &req, path, flags, 0600, NULL);
    uv_fs_req_cleanup(&req);
    return r;
}

/**
 * Closes a file.
 * @param file  the file
 */
static void file_close(uv_file file) {
    uv_fs_t req;
    uv_fs_close(NULL, &req, file, NULL);
    uv_fs_req_cleanup(&req);
}

/**
 * Waits until a file is on disk.
 * @param file  the file
 * @return      0, or a negative libuv error
 */
static int file_sync(uv_file file) {
    uv_fs_t req;
    int     r = uv_fs_fsync(NULL, &req, file, NULL);
    uv_fs_req_cleanup(&req);
    return r;
}

/**
 * Opens the journal's file for adding to it.
 * @param path  the file
 * @return      the file, or a negative libuv error
 */
static int open_to_append(const char *path) {
    return file_open(path, UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_APPEND);
}

/**
 * Waits until the name of a file is on disk: on Linux that takes a sync of
 * its directory. Windows has no such thing, and fails to open one.
 * @param path  the file
 */
static void sync_name(const char *path) {
    char *dir   = copy_text(path, "");
    char *slash = strrchr(dir, '/');
    if (slash) {
        slash[slash == dir] = '\0'; /* keep the one of "/" itself */
    }

    uv_file file = file_open(slash ? dir : ".", UV_FS_O_RDONLY);
    if (file >= 0) {
        file_sync(file);
        file_close(file);
    }
    free(dir);
}

/* ---- writing ---- */

/**
 * Writes bytes and waits until they are on disk. Only on a worker thread, or
 * before the loop runs.
 * @param file  the file
 * @param b     the bytes
 * @return      0, or a negative libuv error
 */
static int write_sync(uv_file file, const bytes *b) {
    size_t  done = 0;
    uv_fs_t req;

    /* A write may take only part of it. */
    while (done < b->len) {
        uv_buf_t buf = uv_buf_init((char *)b->data + done, (unsigned)(b->len - done));
        int      n   = uv_fs_write(NULL, &req, file, &buf, 1, -1, NULL);
        uv_fs_req_cleanup(&req);
        if (n <= 0) {
            return n < 0 ? n : UV_EIO;
        }

        done += (size_t)n;
    }
    return file_sync(file);
}

static void flush(at_journal *j);
static void compact(at_journal *j);

/**
 * Writes the batch, on a worker thread.
 * @param w  the work request
 */
static void on_work(uv_work_t *w) {
    at_journal *j = w->data;
    j->error      = write_sync(j->file, &j->writing);
}

/**
 * Called when a batch is on disk: reports that, then writes what was added
 * meanwhile. A failed write ends the program, since continuing would
 * mean promising things we cannot remember.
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
    j->size += j->writing.len;
    j->writing.len = 0;

    j->options.stored(j->writing_to, j->options.ctx);
    j->busy = 0;
    if (j->replace || j->size >= j->limit) {
        compact(j);
    } else {
        flush(j); /* what was appended meanwhile */
    }
}

/**
 * Starts work on a worker thread.
 * @param j     the journal
 * @param work  called on the worker thread
 * @param done  called on the loop thread afterwards
 */
static void start_work(at_journal *j, uv_work_cb work, uv_after_work_cb done) {
    j->busy      = 1;
    j->work.data = j;
    if (uv_queue_work(j->loop, &j->work, work, done) != 0) {
        at_die("cannot write the journal");
    }
}

/**
 * Starts writing what is pending, unless a write is already in progress.
 * @param j  the journal
 */
static void flush(at_journal *j) {
    if (j->busy || !j->pending.len) {
        return;
    }
    bytes b       = j->writing;
    j->writing    = j->pending;
    j->pending    = b;
    j->writing_to = j->appended;
    start_work(j, on_work, on_work_done);
}

/**
 * Adds a record. It is copied; the callback runs later, on the loop thread.
 * Records added meanwhile share one disk sync. A disk error exits the
 * program.
 * @param j  the journal
 * @param r  the record
 * @return   its number
 */
uint64_t at_journal_append(at_journal *j, const at_record *r) {
    encode(&j->pending, r);
    j->appended++;
    flush(j);
    return j->appended;
}

/* ---- compacting ---- */

/**
 * Replaces the file by the records in writing, on a worker thread. Renaming a
 * complete file over the old one leaves one or the other, whatever happens.
 * @param w  the work request
 */
static void on_compact(uv_work_t *w) {
    at_journal *j = w->data;
    uv_fs_t     req;
    uv_file     file = file_open(j->new_path, UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_TRUNC);
    if (file < 0) {
        j->error = file;
        return;
    }
    j->error = write_sync(file, &j->writing);
    file_close(file);

    /* Windows cannot replace a file that is open. */
    if (j->error == 0) {
        file_close(j->file);
        j->error = uv_fs_rename(NULL, &req, j->new_path, j->path, NULL);
        uv_fs_req_cleanup(&req);
        sync_name(j->path);
        j->file = open_to_append(j->path);
    }
}

/**
 * Called when the file has been replaced. If that failed the old one is still
 * complete, so we carry on with it and try again later.
 * @param w       the work request
 * @param status  negative if nothing was done
 */
static void on_compacted(uv_work_t *w, int status) {
    at_journal *j = w->data;
    if (status == 0) {
        status = j->error;
    }
    if (j->file < 0) {
        at_die("cannot open %s: %s", j->path, uv_strerror(j->file));
    }

    if (status < 0 && j->replacing) {
        at_die("cannot replace the journal: %s", uv_strerror(status));
    } else if (status < 0) {
        at_log("warning: cannot compact the journal: %s", uv_strerror(status));
    } else {
        at_log("compacted the journal from %zu to %zu bytes", j->size, j->writing.len);
        j->size = j->writing.len;
    }
    j->limit       = j->size * 2 > j->options.max_size ? j->size * 2 : j->options.max_size;
    j->writing.len = 0;

    if (j->replacing) {
        j->options.stored(j->writing_to, j->options.ctx);
    }
    j->busy = 0;
    if (j->replace) {
        compact(j);
    } else {
        flush(j);
    }
}

/**
 * Adds the record that a file starts with.
 * @param b  the bytes to write
 */
static void encode_version(bytes *b) {
    at_record v = { RECORD_VERSION, FILE_VERSION, "", NULL, 0 };
    encode(b, &v);
}

/**
 * Starts replacing the file by a smaller one. Nothing is being written now,
 * and what is added meanwhile goes to the new file. What was waiting does so
 * too, though it is part of what is saved: if this fails, the old file needs
 * it. But if this must not fail it is dropped.
 * @param j  the journal
 */
static void compact(at_journal *j) {
    j->busy      = 1; /* what is added from here on has to wait */
    j->replacing = j->replace;
    j->replace   = 0;
    if (j->replacing) {
        j->pending.len = 0;
        j->writing_to  = j->appended;
    }

    encode_version(&j->writing);
    j->options.save(j, j->options.ctx);
    start_work(j, on_compact, on_compacted);
}

/**
 * Replaces everything in the file by what the save callback saves. That may be
 * called at once, or after what is being written now.
 * @param j  the journal
 * @return   the number that will be reported as stored once this is done
 */
uint64_t at_journal_replace(at_journal *j) {
    uint64_t number = ++j->appended;
    j->replace      = 1;
    if (!j->busy) {
        compact(j);
    }
    return number;
}

/**
 * Adds a record to the new file. Only from the save callback.
 * @param j  the journal
 * @param r  the record, which is copied
 */
void at_journal_save(at_journal *j, const at_record *r) {
    encode(&j->writing, r);
}

/**
 * Has the file replaced by a smaller one soon. If that fails, the old one stays.
 * @param j  the journal
 */
void at_journal_compact(at_journal *j) {
    j->limit = 0;
}

/* ---- opening ---- */

typedef struct {
    at_journal *j;
    size_t      valid; /* bytes of undamaged records */
    int         started;
} replay;

/**
 * Reports a record read at startup.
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

    /* The first record says which version wrote the file. */
    if (!rp->started) {
        if (r.type != RECORD_VERSION || r.num != FILE_VERSION) {
            at_die("the journal was written by another version of Atlas");
        }
        rp->started = 1;
        rp->valid += AT_FRAME_HEADER + f->len;
        return 0;
    }

    rp->j->options.load(&r, rp->j->options.ctx);
    rp->valid += AT_FRAME_HEADER + f->len;
    return 0;
}

/**
 * Reads a whole file. A file that cannot be opened counts as empty: opening
 * it for writing reports any real problem.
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
 * Cuts damaged records off the end of the file. That is normal after a crash:
 * the last write was cut short, and was never acted on. A copy is kept in case
 * it is something worse.
 * @param j     the journal
 * @param size  size of the file
 * @param keep  how much of it is not damaged
 */
static void repair(const at_journal *j, size_t size, size_t keep) {
    uv_fs_t req;
    char   *copy = copy_text(j->path, ".damaged");
    int     r    = uv_fs_copyfile(NULL, &req, j->path, copy, 0, NULL);
    uv_fs_req_cleanup(&req);
    if (r < 0) {
        at_die("the journal is damaged, and copying it to %s failed: %s", copy, uv_strerror(r));
    }
    at_log("warning: dropping %zu damaged bytes at the end of the journal; the original is in %s", size - keep, copy);
    free(copy);

    /* Not through j->file: on Windows, an append-only handle cannot truncate. */
    uv_file file = file_open(j->path, UV_FS_O_RDWR);
    r            = file;
    if (file >= 0) {
        r = uv_fs_ftruncate(NULL, &req, file, (int64_t)keep, NULL);
        uv_fs_req_cleanup(&req);
        file_close(file);
    }
    if (r < 0) {
        at_die("cannot repair %s: %s", j->path, uv_strerror(r));
    }
}

/**
 * Reports the records in the file, and repairs it if needed.
 * @param j  the journal
 * @return   nonzero if the file has records
 */
static int read_records(at_journal *j) {
    bytes     old = { 0 };
    replay    rp  = { j, 0, 0 };
    at_parser p   = { 0 };
    p.max         = MAX_PAYLOAD;
    read_file(j->path, &old);
    at_parser_feed(&p, old.data, old.len, on_replayed, &rp);
    at_parser_free(&p);

    if (rp.valid < old.len) {
        repair(j, old.len, rp.valid);
    }
    free(old.data);
    j->size = rp.valid;
    return rp.started;
}

/**
 * Opens a journal, creating it if needed, and loads the records in it
 * before this returns. Exits the program if the journal cannot be used.
 * @param loop  the event loop
 * @param path  the file
 * @param o     the options, which are copied
 * @return      the journal
 */
at_journal *at_journal_open(uv_loop_t *loop, const char *path, const at_journal_options *o) {
    at_journal *j = at_xcalloc(1, sizeof *j);
    j->loop       = loop;
    j->path       = copy_text(path, "");
    j->new_path   = copy_text(path, ".new");
    j->options    = *o;
    j->limit      = o->max_size;

    int started = read_records(j);
    j->file     = open_to_append(path);
    if (j->file < 0) {
        at_die("cannot open %s: %s", path, uv_strerror(j->file));
    }
    if (started) {
        return j;
    }

    bytes b = { 0 };
    encode_version(&b);
    int r = write_sync(j->file, &b);
    if (r < 0) {
        at_die("cannot write %s: %s", path, uv_strerror(r));
    }

    sync_name(path);
    j->size = b.len;
    free(b.data);
    return j;
}

/**
 * Commits what is pending, running the loop until that is done, and closes
 * the journal.
 * @param j  the journal
 */
void at_journal_close(at_journal *j) {
    while (j->busy) {
        uv_run(j->loop, UV_RUN_ONCE);
    }
    file_close(j->file);
    free(j->path);
    free(j->new_path);
    free(j->pending.data);
    free(j->writing.data);
    free(j);
}
