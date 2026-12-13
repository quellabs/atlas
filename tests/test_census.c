/* Which instance a recovery follows, from what the workers said. */
#include "check.h"
#include "master/recovery/census.h"

#include <stdio.h>
#include <string.h>

#define A 0xa1ull
#define B 0xb2ull
#define C 0xc3ull
#define E 0xe5ull

/* B follows A, C follows B; E also follows B. */
static at_recovery chain[] = {
    { "prod", 1, B, A, { 0 }, 1, NULL, 0 },
    { "prod", 2, C, B, { 0 }, 2, NULL, 0 }
};
static at_recovery forked[] = {
    { "prod", 1, B, A, { 0 }, 1, NULL, 0 },
    { "prod", 2, E, B, { 0 }, 3, NULL, 0 }
};

static at_instance in_a, in_b, in_c, in_e, none;

static void setup(void) {
    at_instance_set(&in_a, A, 0, 0, NULL);
    at_instance_set(&in_b, B, 1, 0, chain);
    at_instance_set(&in_c, C, 2, 0, chain);
    at_instance_set(&in_e, E, 2, 0, forked);
}

static const at_instance *follow(const at_heard *h, const at_instance *journal, const char *reason) {
    char               why[512] = "";
    const at_instance *f        = at_heard_follow(h, journal, why, sizeof why);
    CHECK(!f == (*why != 0));
    CHECK(!reason || strstr(why, reason));
    return f;
}

static void test_newest(void) {
    at_heard h = { 0 };
    CHECK(!follow(&h, NULL, "no journal"));
    CHECK(follow(&h, &in_a, NULL)->instance == A);

    /* Workers that are behind lie on the chain; one without instance counts not. */
    at_heard_note(&h, "n1", &in_a, 3, 1);
    at_heard_note(&h, "n2", &in_c, 4, 1);
    at_heard_note(&h, "n3", &none, 5, 1);
    CHECK(follow(&h, NULL, NULL)->instance == C);
    CHECK(at_heard_reported(&h.workers[0], &in_c) == AT_REPORTED_ON_CHAIN && at_heard_reported(&h.workers[2], &in_c) == AT_REPORTED_NONE);
    CHECK(follow(&h, &in_c, NULL)->instance == C);

    /* A journal of an older instance would undo what was done since. */
    CHECK(!follow(&h, &in_b, "undo"));

    /* A worker that says again replaces what it said. */
    at_heard_note(&h, "n2", &in_b, 1, 1);
    CHECK(h.n == 3 && at_heard_has(&h, "n2") && !at_heard_has(&h, "n4"));
    CHECK(follow(&h, &in_b, NULL)->instance == B);
    at_heard_clear(&h);
    CHECK(h.n == 0 && !at_heard_has(&h, "n1"));
}

static void test_split(void) {
    at_heard h = { 0 };
    at_heard_note(&h, "n1", &in_c, 1, 1);
    at_heard_note(&h, "n2", &in_e, 1, 1);
    CHECK(!follow(&h, NULL, "split"));
    CHECK(at_heard_reported(&h.workers[1], &in_c) == AT_REPORTED_OTHER);
    at_heard_clear(&h);

    /* A chain that our CA did not sign is not followed. */
    at_heard_note(&h, "n1", &in_c, 1, 0);
    CHECK(!follow(&h, &in_a, "did not sign"));
    CHECK(at_heard_reported(&h.workers[0], &in_a) == AT_REPORTED_OTHER);
    at_heard_clear(&h);
}

int main(void) {
    setup();
    test_newest();
    test_split();
    at_instance_free(&in_a);
    at_instance_free(&in_b);
    at_instance_free(&in_c);
    at_instance_free(&in_e);
    puts("test_census ok");
    return 0;
}
