#include "master/state/replica.h"

#include "atlas/session.h"
#include "core/util.h"
#include "master/state/journal.h"
#include "raft/raft.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define KEEP_ENTRIES   1000 /* for masters that are a little behind */
#define PIECE          (512u * 1024u)
#define RETRY_TICKS    50 /* before connecting again to a master that refused us */
#define MAX_BACKOFF_MS 2000
#define JOIN_TICKS     20 /* between requests to join a cluster */

/* What is in the journal. */
enum {
    J_VOTE = 2, /* id = whom we voted for; num = in which term */
    J_ENTRY,    /* num = its number; data = u64 term, u8 kind, its data */
    J_SNAPSHOT, /* num = the last entry in it; data = u64 term, the masters */
    J_STATE     /* a piece of the state; num = 1 for the last one */
};

/* Another master. We connect to it to send messages. It connects to us to do
 * the same. But a master that is new does not know where the others are, and
 * answers over the connection that the leader has made. */
typedef struct link {
    struct link *next;
    at_replica  *replica;
    char         id[AT_ID_MAX + 1], addr[AT_ADDR_MAX + 1];
    at_client   *client;
    int          ready;
    int          refused;
} link;

/* Something that has to wait until the journal is on disk. */
typedef struct held {
    struct held *next;
    uint64_t     number; /* up to this record */
    char         to[AT_ID_MAX + 1];
    at_buf       message;     /* to send to that master, or if empty */
    uint64_t     index, term; /* the entry that has been stored */
} held;

struct at_replica {
    at_net             *net;
    at_replica_options  options;
    at_replica_handlers h;
    void               *ctx;
    at_raft            *raft;
    at_journal         *journal;
    uv_timer_t          timer;
    uint64_t            ticks;

    uint64_t appended, voted; /* the last record, and the last one with a vote */
    uint64_t stored;          /* on disk up to this one */
    held    *held;
    at_buf   loading; /* the state, while the journal is read */

    link           *links, *old_links;
    at_client      *joiner; /* asks to join a cluster, while we have none */
    int             joining;
    at_raft_members list; /* what the links are for */
    char            leader[AT_ID_MAX + 1];
    int             leading;
    int             removed; /* from the cluster: see at_raft_removed */
    int             stopping;
};

/* ---- sending to other masters ---- */

/**
 * Finds the link to a master that is ready to send on.
 * @param r   the replica
 * @param id  the master
 * @return    the link, or NULL
 */
static const link *ready_link(const at_replica *r, const char *id) {
    for (const link *l = r->links; l; l = l->next) {
        if (l->ready && strcmp(l->id, id) == 0) {
            return l;
        }
    }
    return NULL;
}

/**
 * Sends a message to another master, if it is connected. If not the message
 * is lost, which Raft can deal with.
 * @param r   the replica
 * @param to  the master
 * @param b   the message
 */
static void transmit(const at_replica *r, const char *to, const at_buf *b) {
    const link *l = ready_link(r, to);
    if (l) {
        at_client_send(l->client, AT_MSG_RAFT, 0, b);
        return;
    }
    r->h.send(to, b, r->ctx);
}

/**
 * Adds something that has to wait for the journal.
 * @param r       the replica
 * @param number  until this record is on disk
 * @return        it, to be filled in
 */
static held *hold(at_replica *r, uint64_t number) {
    held **at = &r->held;
    while (*at) {
        at = &(*at)->next;
    }
    *at           = at_xcalloc(1, sizeof **at);
    (*at)->number = number;
    return *at;
}

/**
 * Sends a message for Raft, now or later: see raft.h.
 * @param m    the message
 * @param ctx  the replica
 */
static void on_send(const at_raft_message *m, void *ctx) {
    at_replica *r      = ctx;
    int         urgent = m->kind == AT_RAFT_APPEND || m->kind == AT_RAFT_SNAPSHOT;
    uint64_t    number = urgent ? r->voted : r->appended;
    at_buf      b      = { 0 };
    if (at_encode_raft_message(&b, m) != AT_OK) {
        at_die("cannot encode a message to another master");
    }

    /* It may go once what it speaks of is on disk. */
    if (number <= r->stored) {
        transmit(r, m->to, &b);
        at_buf_free(&b);
        return;
    }
    held *h = hold(r, number);
    snprintf(h->to, sizeof h->to, "%s", m->to);
    h->message = b;
}

/* ---- storing ---- */

/**
 * Adds a record to the journal.
 * @param r     the replica
 * @param type  its type
 * @param num   its number
 * @param id    its ID
 * @param b     its data
 */
static void append(at_replica *r, int type, uint64_t num, const char *id, const at_buf *b) {
    at_record rec = { (uint16_t)type, num, id, b->data, b->len };
    r->appended   = at_journal_append(r->journal, &rec);
}

/**
 * Adds a number to a buffer.
 * @param b  the buffer
 * @param v  the number
 */
static void add_u64(at_buf *b, uint64_t v) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; i++) {
        bytes[i] = (uint8_t)(v >> (56 - 8 * i));
    }
    at_buf_add(b, bytes, sizeof bytes);
}

/**
 * Reads a number.
 * @param p  eight bytes
 * @return   the number
 */
static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

/**
 * Turns an entry into the data of a record.
 * @param b  set to the data
 * @param e  the entry
 */
static void encode_entry(at_buf *b, const at_entry *e) {
    b->len = 0;
    add_u64(b, e->term);
    at_buf_add(b, &e->kind, 1);
    at_buf_add(b, e->data, e->len);
}

/**
 * Stores a vote for Raft.
 * @param term  in which term
 * @param vote  whom we voted for, or ""
 * @param ctx   the replica
 */
static void on_store_vote(uint64_t term, const char *vote, void *ctx) {
    at_replica *r     = ctx;
    at_buf      empty = { 0 };
    append(r, J_VOTE, term, vote, &empty);
    r->voted = r->appended;
}

/**
 * Stores an entry for Raft.
 * @param index  its number
 * @param e      the entry
 * @param ctx    the replica
 */
static void on_store_entry(uint64_t index, const at_entry *e, void *ctx) {
    at_replica *r = ctx;
    at_buf      b = { 0 };
    encode_entry(&b, e);
    append(r, J_ENTRY, index, "", &b);
    at_buf_free(&b);

    held *h  = hold(r, r->appended);
    h->index = index;
    h->term  = e->term;
}

/**
 * Stores everything anew for Raft.
 * @param ctx  the replica
 */
static void on_store_all(void *ctx) {
    at_replica   *r = ctx;
    at_raft_saved s;
    r->appended = r->voted = at_journal_replace(r->journal);

    at_raft_save(r->raft, &s);
    const at_entry *e = at_raft_entry(r->raft, s.last);
    if (e) {
        held *h  = hold(r, r->appended);
        h->index = s.last;
        h->term  = e->term;
    }
    at_buf_free(&s.members);
}

/**
 * Saves a snapshot: the masters and the state.
 * @param r  the replica
 * @param s  the snapshot
 */
static void save_snapshot(at_replica *r, const at_raft_saved *s) {
    at_buf b = { 0 }, state = { 0 };
    add_u64(&b, s->index_term);
    at_buf_add(&b, s->members.data, s->members.len);
    at_record rec = { J_SNAPSHOT, s->index, "", b.data, b.len };
    at_journal_save(r->journal, &rec);

    size_t done = 0;
    r->h.save(&state, r->ctx);

    /* In pieces, each a record; the last says so. */
    do {
        size_t    n     = state.len - done < PIECE ? state.len - done : PIECE;
        at_record piece = { J_STATE, done + n == state.len, "", state.data + done, n };
        at_journal_save(r->journal, &piece);
        done += n;
    } while (done < state.len);

    at_buf_free(&b);
    at_buf_free(&state);
}

/**
 * Saves everything, to replace the journal: the vote, a snapshot, and the
 * entries after it.
 * @param j    the journal
 * @param ctx  the replica
 */
static void on_save(at_journal *j, void *ctx) {
    at_replica   *r = ctx;
    at_raft_saved s;
    at_buf        b = { 0 };
    at_raft_save(r->raft, &s);
    at_record vote = { J_VOTE, s.term, s.vote, NULL, 0 };
    at_journal_save(j, &vote);
    if (s.members.len) {
        save_snapshot(r, &s);
    }

    for (uint64_t i = s.index + 1; i <= s.last; i++) {
        encode_entry(&b, at_raft_entry(r->raft, i));
        at_record rec = { J_ENTRY, i, "", b.data, b.len };
        at_journal_save(j, &rec);
    }
    at_buf_free(&b);
    at_buf_free(&s.members);
    at_raft_trim(r->raft, KEEP_ENTRIES);
}

/**
 * Loads a piece of a snapshot's state, and starts using it if it is the last.
 * @param r    the replica
 * @param rec  the record
 */
static void load_state(at_replica *r, const at_record *rec) {
    at_buf_add(&r->loading, rec->data, rec->len);
    if (rec->num) {
        r->h.restore(r->loading.data, r->loading.len, r->ctx);
        at_buf_free(&r->loading);
    }
}

/**
 * Loads an entry.
 * @param r    the replica
 * @param rec  the record
 * @return     nonzero if it is valid
 */
static int load_entry(at_replica *r, const at_record *rec) {
    if (rec->len < 9) {
        return 0;
    }
    at_entry e = { get_u64(rec->data), rec->data[8], rec->data + 9, (uint32_t)(rec->len - 9) };
    return at_raft_load_entry(r->raft, rec->num, &e);
}

/**
 * Checks whether an entry of the journal is one that we can read: a term, a
 * kind and a record.
 * @param r    the replica
 * @param rec  the entry
 */
static void check_entry(at_replica *r, const at_record *rec) {
    at_record      inner;
    char           id[AT_RECORD_ID_MAX + 1];
    const uint8_t *data = rec->data + 9;
    size_t         left = rec->len - 9;
    if (rec->len > 9 && rec->data[8] == AT_ENTRY_RECORD && at_record_read(&data, &left, &inner, id)) {
        r->h.check(&inner, r->ctx);
    }
}

/**
 * Loads a record of the journal.
 * @param rec  the record
 * @param ctx  the replica
 */
static void on_load(const at_record *rec, void *ctx) {
    at_replica *r  = ctx;
    int         ok = 1;
    switch (rec->type) {
    case J_VOTE:
        at_raft_load_vote(r->raft, rec->num, rec->id);
        break;

    case J_ENTRY:
        check_entry(r, rec);
        ok = load_entry(r, rec);
        break;

    case J_SNAPSHOT:
        ok = rec->len >= 8 && at_raft_load_snapshot(r->raft, rec->num, get_u64(rec->data), rec->data + 8, rec->len - 8);
        break;

    case J_STATE:
        load_state(r, rec);
        break;

    default:
        ok = 0;
    }
    if (!ok) {
        at_die("the journal is not valid");
    }
}

/* ---- Raft's other requests ---- */

/**
 * Applies an entry that has been committed.
 * @param index  its number
 * @param e      the entry
 * @param ctx    the replica
 */
static void on_apply(uint64_t index, const at_entry *e, void *ctx) {
    at_replica    *r = ctx;
    at_record      rec;
    char           id[AT_RECORD_ID_MAX + 1];
    const uint8_t *data = e->data;
    size_t         left = e->len;
    if (e->kind == AT_ENTRY_MASTERS) {
        r->h.masters(index, r->ctx);
        return;
    }

    /* Other entries are Raft's own. */
    if (e->kind != AT_ENTRY_RECORD) {
        return;
    }
    if (!at_record_read(&data, &left, &rec, id)) {
        at_die("the journal holds a record that is not valid");
    }
    r->h.apply(&rec, r->ctx);
}

/**
 * Adds the state to a buffer.
 * @param out  the buffer
 * @param ctx  the replica
 */
static void on_save_state(at_buf *out, void *ctx) {
    at_replica *r = ctx;
    r->h.save(out, r->ctx);
}

/**
 * Replaces the state.
 * @param data  the new one
 * @param len   its length
 * @param ctx   the replica
 */
static void on_restore(const uint8_t *data, size_t len, void *ctx) {
    at_replica *r = ctx;
    at_log("received the whole state from the leader (%zu bytes)", len);
    r->h.restore(data, len, r->ctx);
}

/**
 * Returns a random number.
 * @param ctx  not used
 * @return     the number
 */
static uint32_t on_random(void *ctx) {
    (void)ctx;
    return (uint32_t)at_random64();
}

/**
 * Tells people something.
 * @param text  what to tell
 * @param ctx   not used
 */
static void on_tell(const char *text, void *ctx) {
    (void)ctx;
    at_log("warning: %s", text);
}

/* ---- connecting to other masters ---- */

static void disconnect(at_replica *r, link **at);

/**
 * Takes note that we have been removed from the cluster, once: that is final.
 * We take no part any more, so we stop talking to the other masters.
 * @param r  the replica
 */
static void mark_removed(at_replica *r) {
    if (r->removed) {
        return;
    }
    r->removed = 1;
    while (r->links) {
        disconnect(r, &r->links);
    }
    at_log("this master was removed from the cluster; managers that enter the cluster here need the address of another master");
}

/**
 * Disconnects from a master whose certificate has been blocked. We try again
 * later: perhaps it has another by then.
 * @param l  the link
 */
static void refuse_link(link *l) {
    at_log("the certificate of master %s has been blocked", l->id);
    l->ready   = 0;
    l->refused = 1;
    at_client_stop(l->client);
}

/**
 * Called when connected to another master.
 * @param c    the session
 * @param ctx  the link
 */
static void on_ready(at_client *c, void *ctx) {
    link *l = ctx;
    if (l->replica->h.blocked(at_client_conn(c), l->replica->ctx)) {
        refuse_link(l);
        return;
    }

    if (at_client_state(c) < l->replica->h.version(l->replica->ctx)) {
        at_log("master %s cannot read what the others save", l->id);
        l->refused = 1;
        at_client_stop(c);
        return;
    }
    l->ready = 1;
}

/**
 * Called for a message that came over a link.
 * @param c    the session
 * @param f    the message
 * @param ctx  the link
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    const link *l = ctx;
    if (l->replica->stopping) {
        return;
    }
    if (f->type == AT_MSG_RAFT) {
        at_replica_receive(l->replica, l->id, f);
    } else {
        l->replica->h.message(c, f, l->replica->ctx);
    }
}

/**
 * Called when the connection to another master is lost.
 * @param c       the session
 * @param reason  why, an at_close_reason
 * @param ctx     the link
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)reason;
    ((link *)ctx)->ready = 0;
}

/**
 * Called when another master refuses us. We try again later: perhaps it is
 * being set up.
 * @param c        the session
 * @param code     why, an at_reject_code
 * @param message  the same in words
 * @param ctx      the link
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    link *l    = ctx;
    l->ready   = 0;
    l->refused = 1;

    /* A follower that was removed does not get the list without it; the
     * leader tells it. */
    if (code == AT_REJECT_REMOVED) {
        mark_removed(l->replica);
        return;
    }
    at_log("master %s refused us: %s", l->id, message);
}

/**
 * Connects to another master.
 * @param r  the replica
 * @param m  the master
 */
static void connect_to(at_replica *r, const at_raft_member *m) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal, NULL };

    link *l    = at_xcalloc(1, sizeof *l);
    l->replica = r;
    l->next    = r->links;
    r->links   = l;
    snprintf(l->id, sizeof l->id, "%s", m->id);
    snprintf(l->addr, sizeof l->addr, "%s", m->addr);

    const char       *address = l->addr;
    at_client_options o       = { &address, 1, r->options.id, AT_ROLE_MASTER, 0, MAX_BACKOFF_MS, 0, NULL, NULL, 0, at_raft_list(r->raft)->cluster };
    l->client                 = at_client_start(r->net, &o, &handlers, l);
    if (!l->client) {
        at_log("cannot connect to master %s at %s", l->id, l->addr);
    }
}

/**
 * Disconnects from another master.
 * @param r   the replica
 * @param at  the pointer to its link
 */
static void disconnect(at_replica *r, link **at) {
    link *l      = *at;
    *at          = l->next;
    l->next      = r->old_links; /* to be freed once its connection is closed */
    r->old_links = l;
    l->ready     = 0;
    if (l->client) {
        at_client_stop(l->client);
    }
}

/**
 * Finds a master in the list.
 * @param r   the replica
 * @param id  its ID
 * @return    the master, or NULL
 */
static const at_raft_member *find_member(const at_replica *r, const char *id) {
    const at_raft_members *list = at_raft_list(r->raft);
    for (size_t i = 0; i < list->n; i++) {
        if (strcmp(list->members[i].id, id) == 0) {
            return &list->members[i];
        }
    }
    return NULL;
}

/**
 * Connects to the masters in the list, and only those; to none once we have
 * been removed.
 * @param r  the replica
 */
static void update_links(at_replica *r) {
    const at_raft_members *list = at_raft_list(r->raft);
    if (r->removed) {
        return;
    }

    for (link **at = &r->links; *at;) {
        const link           *l = *at;
        const at_raft_member *m = find_member(r, l->id);
        if (!m || strcmp(m->addr, l->addr) != 0 || l->refused) {
            disconnect(r, at);
        } else {
            at = &(*at)->next;
        }
    }

    for (size_t i = 0; i < list->n; i++) {
        const at_raft_member *m = &list->members[i];
        const link           *l = r->links;
        while (l && strcmp(l->id, m->id) != 0) {
            l = l->next;
        }
        if (!l && strcmp(m->id, r->options.id) != 0) {
            connect_to(r, m);
        }
    }
}

/* ---- after everything that happens ---- */

/**
 * Notices who leads now.
 * @param r  the replica
 */
static void watch_leader(at_replica *r) {
    const char *leader = at_raft_leader(r->raft);
    if (leader && strcmp(leader, r->leader) != 0) {
        snprintf(r->leader, sizeof r->leader, "%s", leader);
        at_log("master %s leads, term %llu", leader, (unsigned long long)at_raft_term(r->raft));
    }

    int leading = at_raft_leading(r->raft);
    if (leading != r->leading) {
        r->leading = leading;
        if (!leading) {
            at_log("no longer the leader");
        }
        r->h.lead(leading, r->ctx);
    }
}

/**
 * Notices that we have been removed from the cluster, as a leader does that
 * applies the list without it.
 * @param r  the replica
 */
static void watch_removed(at_replica *r) {
    if (at_raft_removed(r->raft)) {
        mark_removed(r);
    }
}

/**
 * Deals with what Raft has changed. Called whenever it may have.
 * @param r  the replica
 */
static void settle(at_replica *r) {
    const at_raft_members *list = at_raft_list(r->raft);
    if (memcmp(list, &r->list, sizeof *list) != 0) {
        r->list = *list;
        update_links(r);
    }

    /* A leader that was removed steps down: its managers are told why. */
    watch_removed(r);
    watch_leader(r);
}

/**
 * Called when records are on disk.
 * @param number  up to this one
 * @param ctx     the replica
 */
static void on_stored(uint64_t number, void *ctx) {
    at_replica *r = ctx;
    r->stored     = number;
    if (r->stopping) {
        return;
    }

    /* What waited for these records may go now. */
    for (held **at = &r->held; *at;) {
        held *h = *at;
        if (h->number > number) {
            at = &h->next;
            continue;
        }

        *at = h->next;
        if (h->message.len) {
            transmit(r, h->to, &h->message);
        } else {
            at_raft_stored(r->raft, h->index, h->term);
        }
        at_buf_free(&h->message);
        free(h);
    }
    settle(r);
}

/**
 * Frees the links that were disconnected, as far as that is done.
 * @param r  the replica
 */
static void free_old_links(at_replica *r) {
    for (link **at = &r->old_links; *at;) {
        link *l = *at;
        if (l->client && !at_client_gone(l->client)) {
            at = &l->next;
            continue;
        }
        *at = l->next;
        at_client_free(l->client);
        free(l);
    }
}

static void keep_joining(at_replica *r);
static void keep_api(at_replica *r);

/**
 * Called ten times a second.
 * @param timer  the timer
 */
static void on_tick(uv_timer_t *timer) {
    at_replica *r = timer->data;
    at_raft_tick(r->raft);
    keep_joining(r);
    if (++r->ticks % RETRY_TICKS == 0) {
        update_links(r);
        free_old_links(r);
        keep_api(r);
    }
    settle(r);
}

/* ---- what the master wants ---- */

/**
 * Records a change. It takes effect once it is committed.
 * @param r       the replica
 * @param record  the change
 * @return        0 if we are not the leader
 */
int at_replica_propose(at_replica *r, const at_record *record) {
    at_buf b = { 0 };
    at_record_write(&b, record);
    uint64_t index = at_raft_propose(r->raft, b.data, b.len);
    at_buf_free(&b);
    return index != 0;
}

/**
 * Handles a message from another master.
 * @param r     the replica
 * @param from  the master's ID
 * @param f     the message
 */
void at_replica_receive(at_replica *r, const char *from, const at_frame *f) {
    at_arena        arena = { 0 };
    at_raft_message m;
    if (at_decode_raft_message(&arena, f->data, f->len, &m) == AT_OK) {
        at_raft_receive(r->raft, from, &m);
        settle(r);
    } else {
        at_log("bad message from master %s", from);
    }
    at_arena_free(&arena);
}

/**
 * Checks, as the leader, whether a master of this cluster has been removed
 * from it: see at_raft_gone.
 * @param r        the replica
 * @param id       the master
 * @param cluster  the cluster that it says it belongs to, or 0
 * @return         nonzero if so
 */
int at_replica_gone(const at_replica *r, const char *id, uint64_t cluster) {
    return at_raft_gone(r->raft, id, cluster);
}

/**
 * Checks whether we are the leader.
 * @param r  the replica
 * @return   nonzero if so
 */
int at_replica_leading(const at_replica *r) {
    return r->leading && at_raft_leading(r->raft);
}

/**
 * Tells where the leader is.
 * @param r  the replica
 * @return   its address, or NULL if it is not known, or is us
 */
const char *at_replica_leader_address(const at_replica *r) {
    const char           *id = at_raft_leader(r->raft);
    const at_raft_member *m  = id && strcmp(id, r->options.id) != 0 ? find_member(r, id) : NULL;
    return m ? m->addr : NULL;
}

/**
 * Tells where managers reach the leader.
 * @param r  the replica
 * @return   its API address, or NULL if it is not known, or is us
 */
const char *at_replica_leader_api(const at_replica *r) {
    const char           *id = at_raft_leader(r->raft);
    const at_raft_member *m  = id && strcmp(id, r->options.id) != 0 ? find_member(r, id) : NULL;
    return m ? m->api : NULL;
}

/**
 * Checks whether we have been removed from the cluster. Unlike a master that
 * knows no leader for now, one that has been removed will not know one again.
 * @param r  the replica
 * @return   nonzero if so
 */
int at_replica_removed(const at_replica *r) {
    return r->removed;
}

/**
 * Checks whether some master leads, as far as we know: we, or another.
 * @param r  the replica
 * @return   nonzero if so
 */
int at_replica_has_leader(const at_replica *r) {
    return at_raft_leader(r->raft) != NULL;
}

/**
 * Makes us the only master of another instance of the cluster, from the state
 * as it is: see docs/recovery.md. The record is its first, stored with it.
 * @param r         the replica
 * @param instance  the new instance, which is the cluster's number for Raft
 * @param addr      where other masters reach us
 * @param record    the first record
 */
void at_replica_recover(at_replica *r, uint64_t instance, const char *addr, const at_record *record) {
    at_buf b = { 0 };
    at_record_write(&b, record);
    at_raft_restart(r->raft, instance, addr, r->options.api, b.data, b.len);
    at_buf_free(&b);
    settle(r);
}

/**
 * Lists the masters.
 * @param r  the replica
 * @return   the list
 */
const at_raft_members *at_replica_members(const at_replica *r) {
    return at_raft_list(r->raft);
}

/**
 * Checks whether a master takes part, as the leader sees it.
 * @param r   the replica
 * @param id  its ID
 * @return    nonzero if it does
 */
int at_replica_heard(const at_replica *r, const char *id) {
    return at_raft_heard(r->raft, id);
}

/**
 * Describes the masters, as the leader sees them.
 * @param r    the replica
 * @param out  set to an encoded at_master_list
 * @return     nonzero on success
 */
int at_replica_list(const at_replica *r, at_buf *out) {
    const at_raft_members *list                  = at_raft_list(r->raft);
    at_master              items[AT_MAX_MASTERS] = { 0 };
    for (size_t i = 0; i < list->n; i++) {
        const at_raft_member *m      = &list->members[i];
        uint8_t               status = at_raft_heard(r->raft, m->id) ? AT_MASTER_UP : AT_MASTER_DOWN;
        items[i]                     = (at_master){ m->id, m->addr, m->api, (uint8_t)m->voter, status };

        /* Only the leader describes them. */
        if (strcmp(m->id, r->options.id) == 0) {
            items[i].status = AT_MASTER_LEADER;
        }
    }
    at_master_list m = { list->cluster, items, (uint32_t)list->n };
    return at_encode_master_list(out, &m) == AT_OK;
}

/**
 * Removes a master.
 * @param r      the replica
 * @param id     its ID
 * @param index  set to the number of the entry that does it
 * @return       NULL, or why it cannot be done
 */
const char *at_replica_remove(at_replica *r, const char *id, uint64_t *index) {
    return at_raft_remove(r->raft, id, index);
}

/**
 * Works out where the other masters reach one that asks to join: where it
 * says, or else at the address it connects from, at its port.
 * @param join  what it asked
 * @param from  the address it connects from, without a port
 * @param out   set to the address
 * @param size  room in out
 * @return      nonzero if it fits
 */
static int join_address(const at_join *join, const char *from, char *out, size_t size) {
    int n = *join->addr ? snprintf(out, size, "%s", join->addr) : snprintf(out, size, strchr(from, ':') ? "[%s]:%u" : "%s:%u", from, join->port);
    return n > 0 && (size_t)n < size && (*join->addr || join->port);
}

/**
 * Decides about a master that asks to join, while we lead: see docs/setup.md.
 * A change that cannot be made now, while another is under way, is made when
 * it asks again.
 * @param r     the replica
 * @param id    its ID
 * @param join  what it asked
 * @param from  the address it connects from, without a port
 * @param why   set to why it is refused
 * @param size  room in why
 * @return      nonzero if it is refused
 */
int at_replica_join(at_replica *r, const char *id, const at_join *join, const char *from, char *why, size_t size) {
    const at_raft_members *list = at_raft_list(r->raft);
    const at_raft_member  *m    = find_member(r, id);
    char                   addr[AT_ADDR_MAX + 1];
    if (join->instance && join->instance != list->cluster) {
        snprintf(why, size, "it belongs to another instance of the cluster; to move it to this one, delete its journal and its cluster.json");
        return 1;
    }

    /* One that had a journal of ours, and is not a member, was removed. */
    if (!m && join->instance) {
        snprintf(why, size, "it was removed from the cluster; to let it join again, delete its journal and its cluster.json");
        return 1;
    }

    if (!join_address(join, from, addr, sizeof addr) || !at_addr_allowed(r->net, addr)) {
        snprintf(why, size, "the other masters cannot reach it at %s", *join->addr ? join->addr : from);
        return 1;
    }

    /* Managers have to reach it too, at an address of its own. */
    if (!at_addr_allowed(r->net, join->api)) {
        snprintf(why, size, "managers cannot reach it at %s", join->api);
        return 1;
    }
    if (!m && list->n == AT_MAX_MASTERS) {
        snprintf(why, size, "there are too many masters");
        return 1;
    }

    /* A member that asks has lost its journal. A change that is busy now is
     * made when it asks again. */
    uint64_t    index = 0;
    const char *busy  = m ? at_raft_rejoin(r->raft, id, addr, join->api, &index) : at_raft_add(r->raft, id, addr, join->api, &index);
    if (!busy && index) {
        at_log(m ? "master %s has lost its journal; it takes part again at %s, with a vote once it has caught up" : "master %s joins at %s; it gets a vote once it has caught up", id, addr);
    }
    return 0;
}

/**
 * Changes where managers reach a master, as it has told us while we lead. A
 * change that cannot be made now, while another is under way, is made when it
 * tells us again.
 * @param r    the replica
 * @param id   the master
 * @param api  its API address
 */
void at_replica_set_api(at_replica *r, const char *id, const char *api) {
    uint64_t index = 0;
    if (!at_addr_allowed(r->net, api)) {
        at_log("master %s says that managers reach it at %s, which is not a valid address", id, api);
        return;
    }
    if (!at_raft_set_api(r->raft, id, api, &index) && index) {
        at_log("managers reach master %s at %s now", id, api);
    }
}

/**
 * Sees that our record says where managers reach us now, which may have
 * changed since we last ran. Only the leader changes the list of masters, so
 * another master tells it, again and again until the record says so.
 * @param r  the replica
 */
static void keep_api(at_replica *r) {
    const at_raft_member *m      = find_member(r, r->options.id);
    const char           *leader = at_raft_leader(r->raft);
    if (!m || !leader || strcmp(m->api, r->options.api) == 0) {
        return;
    }
    if (at_replica_leading(r)) {
        at_replica_set_api(r, r->options.id, r->options.api);
        return;
    }

    const link   *l = ready_link(r, leader);
    at_master_api a = { r->options.api };
    at_buf        b = { 0 };
    if (l && at_encode_master_api(&b, &a) == AT_OK) {
        at_client_send(l->client, AT_MSG_MASTER_API, 0, &b);
    }
    at_buf_free(&b);
}

/* ---- starting and stopping ---- */

/* ---- asking to join ---- */

/**
 * Asks the master that we are connected to, to let us join its cluster. One
 * that does not lead sends us on to the leader.
 * @param r  the replica
 */
static void send_join(at_replica *r) {
    const at_replica_options *o = &r->options;
    at_join                   m = { o->instance, o->join_address ? o->join_address : "", o->port, o->api };
    at_buf                    b = { 0 };
    if (at_encode_join(&b, &m) == AT_OK) {
        at_client_send(r->joiner, AT_MSG_JOIN, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Called when connected to a master to ask to join.
 * @param c    the session
 * @param ctx  the replica
 */
static void on_join_ready(at_client *c, void *ctx) {
    (void)c;
    send_join(ctx);
}

/**
 * Called with a message over that session. The leader answers by taking us
 * in, over its own connection to us; so nothing is expected here.
 * @param c    the session
 * @param f    the message
 * @param ctx  the replica
 */
static void on_join_message(at_client *c, const at_frame *f, void *ctx) {
    (void)c;
    (void)f;
    (void)ctx;
}

/**
 * Called when that session is lost; we ask again once it is back.
 * @param c       the session
 * @param reason  why
 * @param ctx     the replica
 */
static void on_join_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)reason;
    (void)ctx;
}

/**
 * Called when the leader refuses us for good.
 * @param c        the session
 * @param code     an at_reject_code
 * @param message  why
 * @param ctx      the replica
 */
static void on_join_fatal(at_client *c, int code, const char *message, void *ctx) {
    at_replica *r = ctx;
    at_log("the cluster refuses this master: %s", message);
    r->joining = 0;
    at_client_stop(c);
    if (code == AT_REJECT_REMOVED) {
        mark_removed(r);
    }
}

/**
 * Starts asking to join a cluster.
 * @param r  the replica
 */
static void start_joining(at_replica *r) {
    static const at_client_handlers handlers = { on_join_ready, on_join_message, on_join_down, on_join_fatal, NULL };

    const at_replica_options *o = &r->options;
    at_client_options         c = { o->masters, o->nmasters, o->id, AT_ROLE_MASTER, 0, MAX_BACKOFF_MS, 0, NULL, NULL, 0, o->instance };
    r->joiner                   = o->nmasters ? at_client_start(r->net, &c, &handlers, r) : NULL;
    r->joining                  = r->joiner != NULL;
    if (!r->joiner) {
        at_log("waiting: there is no master to ask to join; say where they are with --master, or in \"masters\" in its folder");
    }
}

/**
 * Asks again now and then, until we have been taken in.
 * @param r  the replica
 */
static void keep_joining(at_replica *r) {
    if (!r->joining) {
        return;
    }
    if (at_raft_list(r->raft)->n) {
        r->joining = 0;
        at_client_stop(r->joiner);
    } else if (r->ticks % JOIN_TICKS == 0) {
        send_join(r);
    }
}

/**
 * Starts a cluster if we are to, or else asks to join one.
 * @param r  the replica
 */
static void check_cluster(at_replica *r) {
    const at_replica_options *o = &r->options;
    if (at_raft_list(r->raft)->n) {
        return;
    }
    if (o->new_cluster && !o->instance) {
        at_log("starting a new cluster");
        at_raft_init(r->raft, at_random64(), o->address, o->api);
        return;
    }

    /* A master that belonged to a cluster must not start another. */
    if (o->instance) {
        at_log("there is no cluster in the journal %s, but this master belonged to one: it has lost its journal. Asking to take part again", o->path);
    } else {
        at_log("there is no cluster in the journal %s; asking to join one", o->path);
    }
    start_joining(r);
}

/**
 * Starts taking part: reads the journal, and connects to the other masters.
 * Exits the program if the journal cannot be used.
 * @param net  the network
 * @param o    the options; what they point to must stay
 * @param h    the callbacks, which are copied
 * @param ctx  passed to them
 * @return     the replica
 */
at_replica *at_replica_start(at_net *net, const at_replica_options *o, const at_replica_handlers *h, void *ctx) {
    static const at_raft_host host = { on_send, on_store_vote, on_store_entry, on_store_all, on_apply, on_save_state, on_restore, on_random, on_tell };

    at_replica *r = at_xcalloc(1, sizeof *r);
    r->net        = net;
    r->options    = *o;
    r->h          = *h;
    r->ctx        = ctx;
    r->raft       = at_raft_create(o->id, &host, r);

    at_journal_options jo = { on_load, on_stored, on_save, r, o->compact_size };
    r->journal            = at_journal_open(at_net_loop(net), o->path, &jo);
    check_cluster(r);

    uv_timer_init(at_net_loop(net), &r->timer);
    r->timer.data = r;
    uv_timer_start(&r->timer, on_tick, AT_RAFT_TICK_MS, AT_RAFT_TICK_MS);
    settle(r);
    return r;
}

/**
 * Has old records removed from the journal soon.
 * @param r  the replica
 */
void at_replica_compact(at_replica *r) {
    at_journal_compact(r->journal);
}

/**
 * Disconnects from the masters whose certificate has been blocked.
 * @param r  the replica
 */
void at_replica_check_links(at_replica *r) {
    for (link *l = r->links; l; l = l->next) {
        if (!l->ready || !r->h.blocked(at_client_conn(l->client), r->ctx)) {
            continue;
        }
        refuse_link(l);
    }
}

/**
 * Stops taking part. Call it before at_net_destroy.
 * @param r  the replica
 */
void at_replica_stop(at_replica *r) {
    r->stopping = 1;
    uv_close((uv_handle_t *)&r->timer, NULL);
    if (r->joining) {
        at_client_stop(r->joiner);
    }
    while (r->links) {
        disconnect(r, &r->links);
    }
    at_journal_close(r->journal);
}

/**
 * Frees a replica. Call it after at_net_destroy.
 * @param r  the replica
 */
void at_replica_free(at_replica *r) {
    while (r->old_links) {
        link *l      = r->old_links;
        r->old_links = l->next;
        at_client_free(l->client);
        free(l);
    }

    while (r->held) {
        held *h = r->held;
        r->held = h->next;
        at_buf_free(&h->message);
        free(h);
    }

    at_client_free(r->joiner);
    at_raft_free(r->raft);
    at_buf_free(&r->loading);
    free(r);
}
