#include "check.h"
#include "core/map.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MANY 5000

static void *value(int i) {
    return (void *)(uintptr_t)(i + 1);
}

/* A key is a pair: where one string ends and the other starts counts. */
static void test_pairs(void) {
    at_map *m = at_map_create();
    int     a = 1, b = 2, x = 3;
    CHECK(m && !at_map_get(m, "a", "bc") && at_map_count(m) == 0);
    CHECK(at_map_put(m, "a", "bc", &a) && at_map_put(m, "ab", "c", &b) && at_map_put(m, "abc", "", &x));
    CHECK(at_map_get(m, "a", "bc") == &a && at_map_get(m, "ab", "c") == &b && at_map_get(m, "abc", "") == &x);
    CHECK(!at_map_get(m, "", "abc") && at_map_count(m) == 3);

    /* Putting it again replaces what it leads to. */
    CHECK(at_map_put(m, "a", "bc", &x) && at_map_get(m, "a", "bc") == &x && at_map_count(m) == 3);
    at_map_remove(m, "a", "bc");
    at_map_remove(m, "a", "bc"); /* not there: nothing happens */
    CHECK(!at_map_get(m, "a", "bc") && at_map_get(m, "ab", "c") == &b && at_map_count(m) == 2);
    at_map_free(m, NULL);
}

/* After many keys are put and some removed, every other one is still found. */
static void test_many(void) {
    at_map *m = at_map_create();
    char    key[16];
    for (int i = 0; i < MANY; i++) {
        snprintf(key, sizeof key, "k%d", i);
        CHECK(at_map_put(m, key, i % 2 ? "odd" : "", value(i)));
    }
    for (int i = 0; i < MANY; i += 3) {
        snprintf(key, sizeof key, "k%d", i);
        at_map_remove(m, key, i % 2 ? "odd" : "");
    }
    CHECK(at_map_count(m) == MANY - (MANY + 2) / 3);

    for (int i = 0; i < MANY; i++) {
        snprintf(key, sizeof key, "k%d", i);
        CHECK(at_map_get(m, key, i % 2 ? "odd" : "") == (i % 3 ? value(i) : NULL));
        CHECK(!at_map_get(m, key, i % 2 ? "" : "odd"));
    }

    /* What was removed can be put again. */
    for (int i = 0; i < MANY; i += 3) {
        snprintf(key, sizeof key, "k%d", i);
        CHECK(at_map_put(m, key, i % 2 ? "odd" : "", value(i)));
    }
    for (int i = 0; i < MANY; i++) {
        snprintf(key, sizeof key, "k%d", i);
        CHECK(at_map_get(m, key, i % 2 ? "odd" : "") == value(i));
    }
    CHECK(at_map_count(m) == MANY);
    at_map_free(m, NULL);
}

static int freed;

static void count_free(void *v) {
    (void)v;
    freed++;
}

/* Freeing the map frees what its keys lead to, each once. */
static void test_free(void) {
    at_map *m = at_map_create();
    for (int i = 0; i < 100; i++) {
        char key[16];
        snprintf(key, sizeof key, "%d", i);
        CHECK(at_map_put(m, key, "", value(i)));
    }
    at_map_remove(m, "7", "");
    at_map_free(m, count_free);
    CHECK(freed == 99);
    at_map_free(NULL, count_free);
}

int main(void) {
    test_pairs();
    test_many();
    test_free();
    puts("test_map ok");
    return 0;
}
