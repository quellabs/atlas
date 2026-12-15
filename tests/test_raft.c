/* Simulates clusters of masters: their disks, their network and their clock.
 * Everything that can go wrong does, and the rules of Raft must hold anyway.
 *
 *   test_raft [FIRST [LAST]]   runs these simulations; each number is one */
#include "check.h"
#include "core/util.h"
#include "raft/raft.h"

#include <string.h>

#define NODES   6
#define ENTRIES 20000
#define STEP_MS 5

static uint64_t seed, rng;
static uint64_t now;

static uint32_t roll(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)((rng * 0x2545f4914f6cdd1dull >> 33) % n);
}

#define REQUIRE(x)                                                                                        \
    do {                                                                                                  \
        if (!(x)) {                                                                                       \
            fprintf(stderr, "seed %llu at %llu ms: ", (unsigned long long)seed, (unsigned long long)now); \
            CHECK(x);                                                                                     \
        }                                                                                                 \
    } while (0)

/* ---- disks ---- */

typedef struct {
    uint64_t term;
    char     vote[AT_ID_MAX + 1];
    uint64_t index, index_term; /* of the snapshot */
    uint64_t hash;              /* the state in it */
    at_buf   members;
    at_entry items[ENTRIES];
    uint64_t last;
} disk;

typedef struct op {
    struct op *next;

    enum {
        OP_VOTE,
        OP_ENTRY,
        OP_ALL,
        OP_SEND,
        OP_STORED
    } kind;

    uint64_t  at; /* when it reaches the disk */
    uint64_t  index, term, hash;
    char      vote[AT_ID_MAX + 1];
    at_entry  entry;
    at_entry *entries; /* OP_ALL */
    uint64_t  last;
    at_buf    buf; /* OP_ALL: members; OP_SEND: the message */
    int       to;
} op;

typedef struct {
    at_raft *raft; /* NULL if it is not running */
    disk     disk;
    op      *ops, **tail;
    int      votes; /* not on disk yet */
    uint64_t busy_until;
    uint64_t hash;
    uint64_t next_tick;
    uint64_t start_at;
} node;

static node nodes[NODES];
static char names[NODES][8];

/* ---- what must be true ---- */

static uint64_t hash_after[ENTRIES];
static int      known[ENTRIES];
static uint64_t highest; /* the last entry applied by anyone */
static int      leaders[ENTRIES];

static struct {
    uint64_t elections, records, restarts, snapshots, changes, promotions, cuts;
} totals;

static uint64_t mix(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

static void agreed(uint64_t index, uint64_t hash) {
    REQUIRE(index < ENTRIES);
    if (known[index]) {
        REQUIRE(hash_after[index] == hash); /* nobody ever applies anything else here */
    }
    known[index]      = 1;
    hash_after[index] = hash;
    if (index > highest) {
        highest = index;
    }
}

/* ---- network ---- */

typedef struct packet {
    struct packet *next;
    uint64_t       at;
    int            from, to;
    at_buf         buf;
} packet;

static packet *packets;
static int     cut_off[NODES][NODES];
static int     loss, slowness; /* per mille */

static void post(int from, int to, const at_buf *b) {
    if (cut_off[from][to] || (int)roll(1000) < loss) {
        return;
    }
    int copies = (int)roll(1000) < loss ? 2 : 1;
    while (copies--) {
        packet *p = at_xcalloc(1, sizeof *p);
        p->at     = now + 1 + roll((int)roll(1000) < slowness ? 1500 : 20);
        p->from   = from;
        p->to     = to;
        at_buf_add(&p->buf, b->data, b->len);
        p->next = packets;
        packets = p;
    }
}

static int place(const char *id) {
    for (int i = 0; i < NODES; i++) {
        if (strcmp(names[i], id) == 0) {
            return i;
        }
    }
    CHECK(0);
    return -1;
}

static void deliver(const packet *p) {
    at_arena        arena = { 0 };
    at_raft_message m;
    CHECK(at_decode_raft_message(&arena, p->buf.data, p->buf.len, &m) == AT_OK);
    if (nodes[p->to].raft && !cut_off[p->from][p->to]) {
        at_raft_receive(nodes[p->to].raft, names[p->from], &m);
    }
    at_arena_free(&arena);
}

static void drop_packets(int node_gone) {
    for (packet **at = &packets; *at;) {
        packet *p = *at;
        if (node_gone < 0 || p->from == node_gone || p->to == node_gone) {
            *at = p->next;
            at_buf_free(&p->buf);
            free(p);
        } else {
            at = &p->next;
        }
    }
}

static void run_network(void) {
    for (packet **at = &packets; *at;) {
        packet *p = *at;
        if (p->at > now) {
            at = &p->next;
            continue;
        }
        *at = p->next;
        deliver(p); /* may add packets, at the front */
        at_buf_free(&p->buf);
        free(p);
        at = &packets;
    }
}

/* ---- the host ---- */

static op *queue(node *n, int kind) {
    op *o   = at_xcalloc(1, sizeof *o);
    o->kind = kind;
    if (kind != OP_SEND && kind != OP_STORED) {
        uint64_t start = n->busy_until > now ? n->busy_until : now;
        n->busy_until  = start + 1 + roll(roll(50) ? 8 : 400);
    }
    o->at    = n->busy_until;
    *n->tail = o;
    n->tail  = &o->next;
    return o;
}

static at_entry copy_entry(const at_entry *e) {
    at_entry c    = *e;
    uint8_t *data = at_xcalloc(1, e->len + 1u);
    if (e->len) {
        memcpy(data, e->data, e->len);
    }
    c.data = data;
    return c;
}

static void on_send(const at_raft_message *m, void *ctx) {
    node  *n  = ctx;
    int    to = place(m->to), urgent = m->kind == AT_RAFT_APPEND || m->kind == AT_RAFT_SNAPSHOT;
    at_buf b = { 0 };
    CHECK(at_encode_raft_message(&b, m) == AT_OK);
    if (n->ops && !(urgent && !n->votes)) {
        op *o  = queue(n, OP_SEND);
        o->to  = to;
        o->buf = b;
        return;
    }
    post((int)(n - nodes), to, &b);
    at_buf_free(&b);
}

static void on_vote(uint64_t term, const char *vote, void *ctx) {
    op *o   = queue(ctx, OP_VOTE);
    o->term = term;
    strcpy(o->vote, vote);
    ((node *)ctx)->votes++;
}

static void on_entry(uint64_t index, const at_entry *e, void *ctx) {
    op *o    = queue(ctx, OP_ENTRY);
    o->index = index;
    o->entry = copy_entry(e);
    op *s    = queue(ctx, OP_STORED);
    s->index = index;
    s->term  = e->term;
}

static void store_all(node *n);

static void on_all(void *ctx) {
    store_all(ctx);
}

static void on_apply(uint64_t index, const at_entry *e, void *ctx) {
    node *n = ctx;
    n->hash = mix(n->hash, &index, sizeof index);
    n->hash = mix(n->hash, &e->term, sizeof e->term);
    n->hash = mix(n->hash, e->data, e->len);
    agreed(index, n->hash);
    totals.records += e->kind == AT_ENTRY_RECORD;
}

static uint8_t padding[300000]; /* so that it takes several pieces */

static void fill_padding(void) {
    for (size_t i = 0; i < sizeof padding; i++) {
        padding[i] = (uint8_t)(i * i >> 7);
    }
}

static void on_save(at_buf *out, void *ctx) {
    fill_padding();
    at_buf_add(out, &((node *)ctx)->hash, 8);
    at_buf_add(out, padding, seed % 3 ? 1000 : sizeof padding);
}

static void on_restore(const uint8_t *data, size_t len, void *ctx) {
    REQUIRE(len == 8 + (seed % 3 ? 1000u : 300000u));
    memcpy(&((node *)ctx)->hash, data, 8);
    fill_padding();
    REQUIRE(memcmp(data + 8, padding, len - 8) == 0);
    totals.snapshots++;
}

static uint32_t on_random(void *ctx) {
    (void)ctx;
    return roll(1u << 30);
}

static void on_tell(const char *text, void *ctx) {
    (void)ctx;
    REQUIRE(strstr(text, "journal is gone")); /* an old leader may not know that it was removed */
}

static const at_raft_host host = { on_send, on_vote, on_entry, on_all, on_apply, on_save, on_restore, on_random, on_tell };

/* Stores a snapshot of the state, and the entries after it. */
static void store_all(node *n) {
    at_raft_saved s;
    at_raft_save(n->raft, &s);
    op *o   = queue(n, OP_ALL);
    o->term = s.term;
    strcpy(o->vote, s.vote);
    o->index      = s.index;
    o->entry.term = s.index_term;
    o->hash       = n->hash;
    o->last       = s.last;
    o->buf        = s.members;
    o->entries    = at_xcalloc((size_t)(s.last - s.index) + 1, sizeof *o->entries);
    for (uint64_t i = s.index + 1; i <= s.last; i++) {
        o->entries[i - s.index] = copy_entry(at_raft_entry(n->raft, i));
    }
    op *t    = queue(n, OP_STORED);
    t->index = s.last;
    t->term  = s.last > s.index ? at_raft_entry(n->raft, s.last)->term : s.index_term;
    n->votes++;
    if (s.last == s.index) {
        t->index = 0;
    }
}

static void disk_cut(disk *d, uint64_t from) {
    for (uint64_t i = from; i <= d->last; i++) {
        free((void *)(uintptr_t)d->items[i].data);
        d->items[i].data = NULL;
    }
    if (from <= d->last) {
        d->last = from - 1;
    }
}

static void disk_do(node *n, op *o) {
    disk *d = &n->disk;
    switch (o->kind) {
    case OP_VOTE:
        d->term = o->term;
        strcpy(d->vote, o->vote);
        n->votes--;
        break;
    case OP_ENTRY:
        disk_cut(d, o->index);
        REQUIRE(o->index == d->last + 1);
        d->items[o->index] = o->entry;
        o->entry.data      = NULL;
        d->last            = o->index;
        break;
    case OP_ALL:
        disk_cut(d, d->index + 1);
        d->term = o->term;
        strcpy(d->vote, o->vote);
        d->index      = o->index;
        d->index_term = o->entry.term;
        d->hash       = o->hash;
        at_buf_free(&d->members);
        d->members = o->buf;
        memset(&o->buf, 0, sizeof o->buf);
        for (uint64_t i = o->index + 1; i <= o->last; i++) {
            d->items[i] = o->entries[i - o->index];
        }
        d->last = o->last;
        free(o->entries);
        o->entries = NULL;
        n->votes--;
        break;
    case OP_SEND:
        post((int)(n - nodes), o->to, &o->buf);
        break;
    case OP_STORED:
        at_raft_stored(n->raft, o->index, o->term);
        break;
    }
}

static void op_free(op *o) {
    free((void *)(uintptr_t)o->entry.data);
    if (o->entries) {
        for (uint64_t i = o->index + 1; i <= o->last; i++) {
            free((void *)(uintptr_t)o->entries[i - o->index].data);
        }
        free(o->entries);
    }
    at_buf_free(&o->buf);
    free(o);
}

static void run_disk(node *n) {
    while (n->ops && n->ops->at <= now) {
        op *o  = n->ops;
        n->ops = o->next;
        if (!n->ops) {
            n->tail = &n->ops;
        }
        disk_do(n, o);
        op_free(o);
    }
}

/* ---- nodes ---- */

static void crash(node *n) {
    at_raft_free(n->raft);
    n->raft = NULL;
    while (n->ops) {
        op *o  = n->ops;
        n->ops = o->next;
        op_free(o);
    }
    n->tail  = &n->ops;
    n->votes = 0;
}

static void wipe(node *n) {
    crash(n);
    disk_cut(&n->disk, n->disk.index + 1);
    at_buf_free(&n->disk.members);
    memset(&n->disk, 0, sizeof n->disk);
    drop_packets((int)(n - nodes));
}

static void start(node *n) {
    const disk *d = &n->disk;
    n->raft       = at_raft_create(names[n - nodes], &host, n);
    n->hash       = 0;
    n->next_tick  = now + roll(AT_RAFT_TICK_MS);
    n->busy_until = now;
    at_raft_load_vote(n->raft, d->term, d->vote);
    if (d->members.len) {
        CHECK(at_raft_load_snapshot(n->raft, d->index, d->index_term, d->members.data, d->members.len));
        n->hash = d->hash;
        agreed(d->index, d->hash);
    }
    for (uint64_t i = d->index + 1; i <= d->last; i++) {
        CHECK(at_raft_load_entry(n->raft, i, &d->items[i]));
    }
}

static node *find_leader(void) {
    node *best = NULL;
    for (int i = 0; i < NODES; i++) {
        if (nodes[i].raft && at_raft_leading(nodes[i].raft) && (!best || at_raft_term(nodes[i].raft) > at_raft_term(best->raft))) {
            best = &nodes[i];
        }
    }
    return best;
}

static void check_leaders(void) {
    for (int i = 0; i < NODES; i++) {
        /* Until its vote is on disk, nobody hears of it. */
        if (nodes[i].raft && at_raft_is_leader(nodes[i].raft) && !nodes[i].votes) {
            uint64_t term = at_raft_term(nodes[i].raft);
            REQUIRE(term < ENTRIES && (leaders[term] == 0 || leaders[term] == i + 1));
            totals.elections += !leaders[term];
            leaders[term] = i + 1;
        }
    }
}

static void step(void) {
    now += STEP_MS;
    for (int i = 0; i < NODES; i++) {
        node *n = &nodes[i];
        if (!n->raft && n->start_at && now >= n->start_at) {
            start(n);
        }
        if (n->raft) {
            run_disk(n);
        }
        if (n->raft && now >= n->next_tick) {
            n->next_tick += AT_RAFT_TICK_MS;
            at_raft_tick(n->raft);
        }
    }
    run_network();
    check_leaders();
}

/* ---- trouble ---- */

static int in_list(const at_raft *r, int i) {
    const at_raft_members *l = at_raft_list(r);
    for (size_t k = 0; k < l->n; k++) {
        if (strcmp(l->members[k].id, names[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void change_members(void) {
    node    *l = find_leader();
    int      i = (int)roll(NODES);
    uint64_t index;
    if (!l) {
        return;
    }
    if (in_list(l->raft, i)) {
        if (at_raft_list(l->raft)->n > 2) {
            totals.changes += at_raft_remove(l->raft, names[i], &index) == NULL;
        }
    } else if (&nodes[i] != l) {
        /* Only once its removal is certain does it start afresh. An old leader
         * may not know; then nothing must come of this. */
        for (int k = 0; k < NODES; k++) {
            if (nodes[k].raft && k != i && in_list(nodes[k].raft, i)) {
                return;
            }
        }
        if (at_raft_add(l->raft, names[i], "x", "a", &index) == NULL) {
            totals.changes++;
            wipe(&nodes[i]);
            nodes[i].start_at = now + 1;
        }
    }
}

static void partition(void) {
    int side[NODES];
    totals.cuts++;
    for (int i = 0; i < NODES; i++) {
        side[i] = (int)roll(2);
    }
    int one_way = roll(4) == 0;
    for (int i = 0; i < NODES; i++) {
        for (int k = 0; k < NODES; k++) {
            cut_off[i][k] = one_way ? side[i] < side[k] : side[i] != side[k];
        }
    }
}

static void trouble(void) {
    node *n = &nodes[roll(NODES)];
    switch (roll(8)) {
    case 0:
    case 1:
        if (n->raft) {
            crash(n);
            n->start_at = now + 1 + roll(roll(2) ? 300 : 6000);
            totals.restarts++;
        }
        break;
    case 2:
        partition();
        break;
    case 3:
        memset(cut_off, 0, sizeof cut_off);
        break;
    case 4:
        loss     = roll(3) ? 0 : (int)roll(300);
        slowness = roll(3) ? 0 : (int)roll(200);
        break;
    case 5:
        if (n->raft && at_raft_list(n->raft)->n && at_raft_applied(n->raft)) {
            store_all(n);
            at_raft_trim(n->raft, roll(20));
        }
        break;
    default:
        change_members();
    }
}

static void propose(void) {
    for (int i = 0; i < NODES; i++) { /* also to one that only thinks it leads */
        if (nodes[i].raft && at_raft_leading(nodes[i].raft)) {
            uint8_t data[600] = { 0 };
            size_t  len       = roll(sizeof data);
            for (size_t k = 0; k < len; k++) {
                data[k] = (uint8_t)roll(256);
            }
            at_raft_propose(nodes[i].raft, data, len);
        }
    }
}

/* Once all is well again, everyone must come to agree. */
static void settle(void) {
    memset(cut_off, 0, sizeof cut_off);
    loss = slowness = 0;
    for (int i = 0; i < NODES; i++) {
        if (!nodes[i].raft) {
            nodes[i].start_at = now + 1;
        }
    }
    for (uint64_t end = now + 30000; now < end;) {
        step();
        if (roll(100) == 0 && end - now > 5000) {
            propose();
        }
    }

    const node *l = find_leader();
    REQUIRE(l);
    REQUIRE(at_raft_applied(l->raft) == highest);
    const at_raft_members *list = at_raft_list(l->raft);
    for (size_t i = 0; i < list->n; i++) {
        const node *n = &nodes[place(list->members[i].id)];
        REQUIRE(list->members[i].voter); /* also newcomers, by now */
        REQUIRE(at_raft_applied(n->raft) == highest && n->hash == l->hash);
        REQUIRE(strcmp(at_raft_leader(n->raft), names[l - nodes]) == 0);
    }
}

static void simulate(uint64_t number) {
    seed = number;
    rng  = (number + 1) * 0x9e3779b97f4a7c15ull;
    now = highest = 0;
    loss = slowness = 0;
    packets         = NULL;
    memset(known, 0, sizeof known);
    memset(leaders, 0, sizeof leaders);
    memset(cut_off, 0, sizeof cut_off);
    for (int i = 0; i < NODES; i++) {
        snprintf(names[i], sizeof names[i], "m%d", i);
        nodes[i].tail     = &nodes[i].ops;
        nodes[i].start_at = 1;
        start(&nodes[i]);
    }
    at_raft_init(nodes[0].raft, 1234, "x", "a");
    while (nodes[0].ops) { /* until it is on disk there is no cluster */
        step();
    }

    int rate = 20 + (int)roll(400); /* how often there is trouble, and work */
    int work = 5 + (int)roll(100);
    for (int i = 0; i < 12000; i++) {
        step();
        if (roll((uint32_t)rate) == 0) {
            trouble();
        }
        if (roll((uint32_t)work) == 0) {
            propose();
        }
    }
    settle();
    for (int i = 0; i < NODES; i++) {
        wipe(&nodes[i]);
        free(nodes[i].raft);
    }
    drop_packets(-1);
}

/* ---- without trouble ---- */

/* Lets time pass for one master alone: its disk works, and it ticks. */
static void pass(node *n, int steps) {
    for (int i = 0; i < steps; i++) {
        now += STEP_MS;
        run_disk(n);
        if (i % 20 == 0) {
            at_raft_tick(n->raft);
        }
    }
}

static void test_alone(void) {
    node *n = &nodes[0];
    seed    = 0;
    rng     = 1;
    now     = 0;
    memset(known, 0, sizeof known);
    strcpy(names[0], "m0");
    n->tail = &n->ops;
    start(n);
    CHECK(at_raft_propose(n->raft, NULL, 0) == 0 && !at_raft_leader(n->raft));
    for (int i = 0; i < 10; i++) {
        at_raft_tick(n->raft);
    }
    CHECK(at_raft_term(n->raft) == 0 && !n->ops); /* not part of a cluster */

    at_raft_init(n->raft, 1, "x", "a");
    at_raft_tick(n->raft);
    CHECK(at_raft_is_leader(n->raft) && !at_raft_leading(n->raft)); /* nothing is on disk */
    CHECK(at_raft_propose(n->raft, NULL, 0) == 0);
    for (int i = 0; i < 200; i++) {
        now += STEP_MS;
        run_disk(n);
    }
    CHECK(at_raft_leading(n->raft) && at_raft_applied(n->raft) == 2);
    uint64_t index = at_raft_propose(n->raft, (const uint8_t *)"x", 1), other;
    CHECK(index == 3 && at_raft_applied(n->raft) == 2);
    CHECK(at_raft_remove(n->raft, "m0", &other) && at_raft_remove(n->raft, "m1", &other));
    CHECK(at_raft_add(n->raft, "m0", "x", "a", &other));

    /* Someone who never shows up takes nothing away. */
    strcpy(names[1], "m1");
    CHECK(!at_raft_add(n->raft, "m1", "x", "a", &other));
    CHECK(at_raft_add(n->raft, "m2", "x", "a", &other)); /* one at a time */
    pass(n, 2000);
    CHECK(at_raft_leading(n->raft) && at_raft_applied(n->raft) == 4);
    CHECK(!at_raft_list(n->raft)->members[1].voter);

    /* One that has lost its journal takes part again, at its new address. */
    CHECK(!at_raft_rejoin(n->raft, "m1", "x", "a", &other) && other == 0); /* still being caught up */
    CHECK(at_raft_rejoin(n->raft, "m0", "x", "a", &other) && at_raft_rejoin(n->raft, "m9", "x", "a", &other));
    CHECK(!at_raft_rejoin(n->raft, "m1", "y", "a", &other) && other == 5);
    CHECK(at_raft_rejoin(n->raft, "m1", "z", "a", &other)); /* one at a time */
    for (int i = 0; i < 200; i++) {
        now += STEP_MS;
        run_disk(n);
    }
    CHECK(at_raft_applied(n->raft) == 5 && !strcmp(at_raft_list(n->raft)->members[1].addr, "y"));

    /* Masters have API addresses of their own, and one that has changed is
     * written down without taking anything else away. */
    CHECK(at_raft_set_api(n->raft, "m9", "b", &other));
    CHECK(!at_raft_set_api(n->raft, "m0", "a", &other) && other == 0); /* nothing has changed */
    CHECK(!at_raft_set_api(n->raft, "m0", "b", &other) && other == 6);
    CHECK(at_raft_set_api(n->raft, "m1", "c", &other)); /* one at a time */
    pass(n, 2000);
    const at_raft_members *list = at_raft_list(n->raft);
    CHECK(at_raft_applied(n->raft) == 6 && !strcmp(list->members[0].api, "b") && !strcmp(list->members[1].api, "a"));
    CHECK(!strcmp(list->members[0].addr, "x") && list->members[0].voter);

    /* It is in the journal: after a crash it is still there. */
    crash(n);
    start(n);
    pass(n, 2000);
    CHECK(at_raft_leading(n->raft) && !strcmp(at_raft_list(n->raft)->members[0].api, "b"));
    CHECK(!at_raft_remove(n->raft, "m1", &other) && other > 6);
    wipe(n);
    drop_packets(-1);
}

/* A recovery: a master starts a new cluster of its own from the state it has,
 * with a first record, in one write. */
static void test_restart(void) {
    node *n = &nodes[0];
    seed    = 0;
    rng     = 1;
    now     = 0;
    memset(known, 0, sizeof known);
    n->tail = &n->ops;
    start(n);
    at_raft_init(n->raft, 1, "x", "a");
    pass(n, 400);
    CHECK(at_raft_propose(n->raft, (const uint8_t *)"a", 1) == 3);
    pass(n, 200);
    uint64_t term = at_raft_term(n->raft), before = at_raft_applied(n->raft);
    CHECK(before == 3);

    /* The state stays; the record follows it, in a new term, with only us. */
    at_raft_restart(n->raft, 7, "y", "a", (const uint8_t *)"recovery", 8);
    CHECK(at_raft_term(n->raft) == term + 1 && !at_raft_leader(n->raft) && !at_raft_leading(n->raft));
    CHECK(at_raft_list(n->raft)->n == 1 && !strcmp(at_raft_list(n->raft)->members[0].addr, "y") && at_raft_list(n->raft)->cluster == 7);
    const at_entry *e = at_raft_entry(n->raft, before + 1);
    CHECK(e && e->term == term + 1 && e->len == 8 && !memcmp(e->data, "recovery", 8));

    /* What is on disk after a crash is all of that, or, before the write, none. */
    pass(n, 200);
    crash(n);
    start(n);
    CHECK(at_raft_term(n->raft) >= term + 1 && at_raft_list(n->raft)->cluster == 7 && at_raft_entry(n->raft, before + 1)->len == 8);
    pass(n, 2000);
    CHECK(at_raft_leading(n->raft) && at_raft_applied(n->raft) > before + 1);
    wipe(n);
    drop_packets(-1);
}

static int      told;
static uint64_t heard_term;

static void note(const char *text, void *ctx) {
    (void)text;
    (void)ctx;
    told++;
}

/* A master that lost its journal must not act as if it had a vote. */
static void test_lost(void) {
    at_raft_host h    = host;
    h.tell            = note;
    nodes[0].tail     = &nodes[0].ops;
    at_raft        *r = at_raft_create("m0", &h, &nodes[0]);
    at_raft_message m = { 0 };
    m.kind            = AT_RAFT_VOTE;
    m.to              = "m0";
    m.cluster         = 1;
    m.term            = 5;
    at_raft_receive(r, "m1", &m);
    m.kind  = AT_RAFT_APPEND;
    m.voter = 1;
    at_raft_receive(r, "m1", &m);
    at_raft_receive(r, "m1", &m);
    heard_term = at_raft_term(r);
    CHECK(told == 1 && heard_term == 0 && !nodes[0].ops && !packets);
    m.voter = 0;
    at_raft_receive(r, "m1", &m);
    CHECK(at_raft_term(r) == 5 && strcmp(at_raft_leader(r), "m1") == 0);
    m.to   = "m7"; /* meant for another */
    m.term = 9;
    at_raft_receive(r, "m1", &m);
    CHECK(at_raft_term(r) == 5);
    at_raft_free(r);
    crash(&nodes[0]);
    drop_packets(-1);
}

/* ---- rules one by one: m0, with m1 and m2 as the test has them ---- */

static at_raft        *raft;
static at_raft_message said; /* the last message */
static int             applied;

static void hear(const at_raft_message *m, void *ctx) {
    (void)ctx;
    said = *m;
}

static void count(uint64_t index, const at_entry *e, void *ctx) {
    (void)e;
    (void)ctx;
    applied = (int)index;
}

static void no_vote(uint64_t term, const char *vote, void *ctx) {
    (void)term;
    (void)vote;
    (void)ctx;
}

static void no_entry(uint64_t index, const at_entry *e, void *ctx) {
    (void)index;
    (void)e;
    (void)ctx;
}

static void tell(const char *from, int kind, uint64_t term, uint64_t index, uint64_t log_term, int ok, at_entry *e) {
    at_raft_message m = { 0 };
    m.kind            = (uint8_t)kind;
    m.to              = "m0";
    m.cluster         = 1;
    m.term            = term;
    m.index           = index;
    m.log_term        = log_term;
    m.ok              = (uint8_t)ok;
    m.entries         = e;
    m.nentries        = e != NULL;
    at_raft_receive(raft, from, &m);
}

/* Its log: 1 is the list, with the first n masters, and 2 is a record. */
static void make_raft(uint32_t n) {
    at_raft_host h       = { hear, no_vote, no_entry, on_all, count, on_save, on_restore, on_random, note };
    at_master    items[] = {
        { "m0", "x", "a", 1, 0 },
        { "m1", "x", "a", 1, 0 },
        { "m2", "x", "a", 1, 0 }
    };
    at_master_list list = { 1, items, n };
    at_buf         b    = { 0 };
    CHECK(at_encode_master_list(&b, &list) == AT_OK);
    at_entry one = { 1, AT_ENTRY_MASTERS, b.data, (uint32_t)b.len }, two = { 2, AT_ENTRY_RECORD, NULL, 0 };
    at_raft_free(raft);
    raft    = at_raft_create("m0", &h, NULL);
    applied = 0;
    at_raft_load_vote(raft, 2, "");
    CHECK(at_raft_load_entry(raft, 1, &one) && at_raft_load_entry(raft, 2, &two));
    CHECK(!at_raft_load_entry(raft, 4, &two));
    at_buf_free(&b);
}

static void make_leader(void) {
    make_raft(3);
    for (int i = 0; i < 40 && said.kind != AT_RAFT_ASK; i++) {
        at_raft_tick(raft);
    }
    tell("m1", AT_RAFT_ASK_REPLY, 3, 0, 0, 1, NULL);
    CHECK(said.kind == AT_RAFT_VOTE && at_raft_term(raft) == 3);
    tell("m1", AT_RAFT_VOTE_REPLY, 3, 0, 0, 0, NULL);
    CHECK(!at_raft_is_leader(raft));
    tell("m1", AT_RAFT_VOTE_REPLY, 3, 0, 0, 1, NULL);
    CHECK(at_raft_is_leader(raft) && said.kind == AT_RAFT_APPEND);
}

static void test_leading(void) {
    uint64_t index;
    make_leader();
    tell("m1", AT_RAFT_APPEND_REPLY, 3, 2, 0, 1, NULL);
    CHECK(applied == 0); /* a majority has 2, but that is of an earlier term */
    tell("m1", AT_RAFT_APPEND_REPLY, 2, 3, 0, 1, NULL);
    CHECK(applied == 0); /* said in an earlier term */
    at_raft_stored(raft, 3, 2);
    tell("m1", AT_RAFT_APPEND_REPLY, 3, 3, 0, 1, NULL);
    CHECK(applied == 0 && !at_raft_leading(raft)); /* what we stored was another 3 */
    at_raft_stored(raft, 3, 3);
    CHECK(applied == 3 && at_raft_leading(raft) && !at_raft_removed(raft));

    /* A master of this cluster that is not in its list was removed. */
    CHECK(!at_raft_gone(raft, "m1", 1) && at_raft_gone(raft, "m3", 1));
    CHECK(!at_raft_gone(raft, "m3", 2)); /* another cluster's */
    CHECK(!at_raft_gone(raft, "m3", 0)); /* one that asks to join */
    tell("m2", AT_RAFT_VOTE, 9, 50, 9, 0, NULL);
    CHECK(at_raft_is_leader(raft) && at_raft_term(raft) == 3); /* there is a leader */

    CHECK(!at_raft_remove(raft, "m0", &index) && index == 4);
    CHECK(!at_raft_gone(raft, "m3", 1)); /* the newest list is not committed yet */
    at_raft_stored(raft, 4, 3);
    tell("m1", AT_RAFT_APPEND_REPLY, 3, 4, 0, 1, NULL);
    CHECK(applied == 3 && at_raft_is_leader(raft) && !at_raft_removed(raft)); /* we no longer count */
    tell("m2", AT_RAFT_APPEND_REPLY, 3, 4, 0, 1, NULL);
    CHECK(applied == 4 && !at_raft_is_leader(raft) && at_raft_removed(raft));

    make_leader();
    for (int i = 0; i < 16; i++) {
        at_raft_tick(raft);
    }
    CHECK(!at_raft_is_leader(raft) && !at_raft_leader(raft)); /* nobody answers */
}

static void test_following(void) {
    at_entry e = { 3, AT_ENTRY_RECORD, NULL, 0 };
    make_raft(3);
    tell("m1", AT_RAFT_APPEND, 3, 2, 1, 0, &e);
    CHECK(said.kind == AT_RAFT_APPEND_REPLY && !said.ok && said.offset == 1); /* our 2 is of term 2 */
    tell("m1", AT_RAFT_APPEND, 3, 2, 2, 0, &e);
    CHECK(said.ok && said.index == 3 && strcmp(at_raft_leader(raft), "m1") == 0);
    tell("m2", AT_RAFT_APPEND, 2, 1, 1, 0, &e);
    CHECK(!said.ok && said.term == 3 && strcmp(at_raft_leader(raft), "m1") == 0);
    CHECK(at_raft_entry(raft, 3)->term == 3 && at_raft_entry(raft, 2)->term == 2);
    tell("m2", AT_RAFT_ASK, 4, 9, 9, 0, NULL);
    CHECK(said.kind == AT_RAFT_ASK_REPLY && !said.ok); /* there is a leader */
    tell("m1", AT_RAFT_VOTE, 2, 9, 9, 0, NULL);
    CHECK(said.kind == AT_RAFT_VOTE_REPLY && !said.ok && said.term == 3);

    /* A list that is replaced does not count any more. */
    at_master items[] = {
        { "m0", "x", "a", 1, 0 }
    };
    at_master_list list = { 1, items, 1 };
    at_buf         b    = { 0 };
    CHECK(at_encode_master_list(&b, &list) == AT_OK);
    at_entry l = { 3, AT_ENTRY_MASTERS, b.data, (uint32_t)b.len }, other = { 4, AT_ENTRY_RECORD, NULL, 0 };
    tell("m1", AT_RAFT_APPEND, 3, 3, 3, 0, &l);
    CHECK(at_raft_list(raft)->n == 1);
    tell("m1", AT_RAFT_APPEND, 4, 3, 3, 0, &other);
    CHECK(said.ok && at_raft_list(raft)->n == 3);
    at_buf_free(&b);
    at_raft_free(raft);
}

int main(int argc, char **argv) {
    uint64_t first = argc > 1 ? strtoull(argv[1], NULL, 10) : 1;
    uint64_t last  = argc > 2 ? strtoull(argv[2], NULL, 10) : argc > 1 ? first
                                                                       : 60;
    strcpy(names[1], "m1");
    test_lost();
    test_alone();
    test_restart();
    test_leading();
    test_following();
    for (uint64_t i = first; i <= last; i++) {
        simulate(i);
    }
    printf("test_raft ok: %llu elections, %llu records applied, %llu crashes, %llu partitions, %llu snapshots, %llu changes of masters\n",
           (unsigned long long)totals.elections, (unsigned long long)totals.records, (unsigned long long)totals.restarts,
           (unsigned long long)totals.cuts, (unsigned long long)totals.snapshots, (unsigned long long)totals.changes);
    return 0;
}
