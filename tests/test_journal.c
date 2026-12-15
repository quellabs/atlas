#include "check.h"
#include "master/state/journal.h"

#include <string.h>
#include <uv.h>

#define PATH "test.journal"
#define LAST 60 /* the record that is damaged, at every byte: kept short, as each is a sync */

static uv_loop_t   loop;
static at_journal *j;
static int         seen;
static uint64_t    stored;
static int         echo; /* append this many more from inside the callback */

static size_t payload(int n) {
    return n == LAST ? 5 : (size_t)n * 3;
}

static void on_record(const at_record *r, void *ctx) {
    (void)ctx;
    char want[32];
    snprintf(want, sizeof want, "id-%d", seen);
    CHECK(r->type == 2 + seen % 5 && r->num == (uint64_t)seen << 33 && strcmp(r->id, want) == 0);
    CHECK(r->len == payload(seen));
    for (size_t i = 0; i < r->len; i++) {
        CHECK(r->data[i] == (uint8_t)(seen + (int)i));
    }
    seen++;
}

static void append(int n) {
    static uint8_t data[4096];
    char           id[32];
    snprintf(id, sizeof id, "id-%d", n);
    for (size_t i = 0; i < payload(n); i++) {
        data[i] = (uint8_t)(n + (int)i);
    }
    at_record r = { (uint16_t)(2 + n % 5), (uint64_t)n << 33, id, data, payload(n) };
    at_journal_append(j, &r);
}

static void on_stored(uint64_t upto, void *ctx) {
    (void)ctx;
    CHECK(upto > stored);
    stored = upto;
    if (echo > 0) {
        echo--;
        append(50 + (int)upto);
    }
}

static void reopen(void) {
    at_journal_options o = { on_record, on_stored, NULL, NULL, 1 << 30 };
    seen                 = 0;
    stored               = 0;
    j                    = at_journal_open(&loop, PATH, &o);
}

static long size(void) {
    FILE *f = fopen(PATH, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static void damage(long at, int truncate) {
    FILE       *f = fopen(PATH, "rb");
    static char buf[1 << 20];
    CHECK(f);
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (truncate) {
        n = (size_t)at;
    } else {
        buf[at] ^= 1;
    }
    f = fopen(PATH, "wb");
    CHECK(f && fwrite(buf, 1, n, f) == n);
    fclose(f);
}

/* ---- compacting: the state is a sum, of which records are the terms ---- */

static uint64_t sum, terms; /* terms are numbered, since some occur twice */
static int      saves;

static void on_term(const at_record *r, void *ctx) {
    CHECK(ctx == &sum && (r->type == 2 || r->type == 3));
    uint64_t n = strtoull(r->id, NULL, 10);
    if (r->type == 3) {
        sum = r->num;
    } else if (n > terms) {
        CHECK(n == terms + 1);
        sum += r->num;
    }
    terms = r->type == 3 || n > terms ? n : terms;
}

static void add(uint64_t term) {
    char id[32];
    snprintf(id, sizeof id, "%llu", (unsigned long long)++terms);
    at_record r = { 2, term, id, NULL, 0 };
    at_journal_append(j, &r);
    sum += term;
}

static void on_save(at_journal *journal, void *ctx) {
    CHECK(journal == j && ctx == &sum);
    char id[32];
    snprintf(id, sizeof id, "%llu", (unsigned long long)terms);
    at_record r = { 3, sum, id, NULL, 0 };
    at_journal_save(j, &r);
    saves++;
    add(1000000); /* while compacting: not saved, and not forgotten */
}

static uint64_t reopen_sum(void) {
    at_journal_options o = { on_term, on_stored, on_save, &sum, 1000 };
    sum = terms = stored = 0;
    j                    = at_journal_open(&loop, PATH, &o);
    return sum;
}

static uint64_t add_many(void) {
    for (uint64_t i = 1; i <= 500; i++) {
        add(i);
        if (i % 7 == 0) {
            uv_run(&loop, i % 2 ? UV_RUN_NOWAIT : UV_RUN_ONCE);
        }
    }
    at_journal_close(j);
    return sum;
}

static void test_compacting(void) {
    uv_fs_t req;
    remove(PATH);
    CHECK(reopen_sum() == 0);
    uint64_t total = add_many();
    CHECK(saves > 5 && size() < 20000);

    /* What a crash left behind is in nobody's way. */
    FILE *f = fopen(PATH ".new", "wb");
    CHECK(f && fputs("half a journal", f) >= 0 && fclose(f) == 0);
    CHECK(reopen_sum() == total);
    total = add_many();

    /* If it cannot be done, the old file stays in use. */
    CHECK(uv_fs_mkdir(NULL, &req, PATH ".new", 0700, NULL) == 0);
    CHECK(reopen_sum() == total);
    int before = saves;
    total      = add_many();
    CHECK(saves > before && saves < before + 20 && size() > 500 * 16);
    CHECK(uv_fs_rmdir(NULL, &req, PATH ".new", NULL) == 0);
    CHECK(reopen_sum() == total);
    total = add_many();
    CHECK(size() < 20000 && reopen_sum() == total);
    at_journal_close(j);
}

/* Replacing: what was appended before it is gone, what comes after it is not. */
static void test_replacing(void) {
    remove(PATH);
    CHECK(reopen_sum() == 0);
    add(1);
    add(2);
    sum        = 100;
    uint64_t n = at_journal_replace(j); /* while the first is being written */
    CHECK(n == 3);
    add(7);
    while (stored < 4) {
        uv_run(&loop, UV_RUN_ONCE);
    }
    uint64_t total = sum;
    at_journal_close(j);
    CHECK(reopen_sum() == total);

    sum = 5;
    CHECK(at_journal_replace(j) == 1); /* while idle */
    sum   = 6;
    total = sum;
    CHECK(at_journal_replace(j) > 1); /* and again, meanwhile */
    at_journal_close(j);
    CHECK(reopen_sum() == total + 1000000);
    at_journal_close(j);
}

int main(void) {
    remove(PATH);
    CHECK(uv_loop_init(&loop) == 0);

    /* Nothing takes effect before it is on disk. */
    reopen();
    CHECK(seen == 0);
    for (int i = 0; i < 50; i++) {
        append(i);
    }
    CHECK(stored == 0);
    at_journal_close(j);
    CHECK(stored == 50 && seen == 0);

    /* Replay, then carry on; appending from the callback works too. */
    reopen();
    CHECK(seen == 50);
    echo = 9;
    append(50);
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(stored == 10);
    at_journal_close(j);
    long whole = size();

    /* A write cut short, at any byte of the last record: the rest survives. */
    reopen();
    append(LAST);
    at_journal_close(j);
    long longer = size();
    for (long cut = whole; cut < longer; cut++) {
        damage(cut, 1);
        reopen();
        CHECK(seen == LAST);
        append(LAST); /* and the journal is usable again */
        at_journal_close(j);
        CHECK(size() == longer);
    }

    /* A flipped bit in the last record is noticed, wherever it is. */
    for (long at = whole; at < longer; at++) {
        damage(at, 0);
        reopen();
        CHECK(seen == LAST);
        append(LAST);
        at_journal_close(j);
    }

    reopen();
    CHECK(seen == LAST + 1);
    at_journal_close(j);
    test_compacting();
    test_replacing();
    CHECK(uv_loop_close(&loop) == 0);
    remove(PATH);
    remove(PATH ".damaged");
    puts("test_journal ok");
    return 0;
}
