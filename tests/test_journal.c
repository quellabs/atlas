#include "check.h"
#include "master/journal.h"

#include <string.h>
#include <uv.h>

#define PATH "test.journal"

static uv_loop_t   loop;
static at_journal *j;
static int         seen;
static int         echo; /* append this many more from inside the callback */

static void on_record(const at_record *r, void *ctx) {
    (void)ctx;
    char want[32];
    snprintf(want, sizeof want, "id-%d", seen);
    CHECK(r->type == 2 + seen % 5 && r->num == (uint64_t)seen << 33 && strcmp(r->id, want) == 0);
    CHECK(r->len == (size_t)seen * 3);
    for (size_t i = 0; i < r->len; i++) {
        CHECK(r->data[i] == (uint8_t)(seen + (int)i));
    }
    seen++;
}

static void append(int n) {
    static uint8_t data[4096];
    char           id[32];
    snprintf(id, sizeof id, "id-%d", n);
    for (size_t i = 0; i < (size_t)n * 3; i++) {
        data[i] = (uint8_t)(n + (int)i);
    }
    at_record r = { (uint16_t)(2 + n % 5), (uint64_t)n << 33, id, data, (size_t)n * 3 };
    at_journal_append(j, &r);
}

static void on_record_echo(const at_record *r, void *ctx) {
    on_record(r, ctx);
    if (echo > 0) {
        echo--;
        append(seen);
    }
}

static void reopen(at_journal_cb cb) {
    seen = 0;
    j    = at_journal_open(&loop, PATH, cb, NULL);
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

int main(void) {
    remove(PATH);
    CHECK(uv_loop_init(&loop) == 0);

    /* Nothing takes effect before it is on disk. */
    reopen(on_record);
    CHECK(seen == 0);
    for (int i = 0; i < 50; i++) {
        append(i);
    }
    CHECK(seen == 0);
    at_journal_close(j);
    CHECK(seen == 50);

    /* Replay, then carry on; appending from the callback works too. */
    reopen(on_record_echo);
    CHECK(seen == 50);
    echo = 9;
    append(50);
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(seen == 60);
    at_journal_close(j);
    long whole = size();

    /* A write cut short, at any byte of the last record: the rest survives. */
    reopen(on_record);
    append(60);
    at_journal_close(j);
    long longer = size();
    for (long cut = whole; cut < longer; cut++) {
        damage(cut, 1);
        reopen(on_record);
        CHECK(seen == 60);
        append(60); /* and the journal is usable again */
        at_journal_close(j);
        CHECK(seen == 61 && size() == longer);
    }

    /* A flipped bit in the last record is noticed, wherever it is. */
    for (long at = whole; at < longer; at++) {
        damage(at, 0);
        reopen(on_record);
        CHECK(seen == 60);
        append(60);
        at_journal_close(j);
    }

    reopen(on_record);
    CHECK(seen == 61);
    at_journal_close(j);
    CHECK(uv_loop_close(&loop) == 0);
    remove(PATH);
    remove(PATH ".damaged");
    puts("test_journal ok");
    return 0;
}
