#include "raft/raft.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* In ticks. */
#define ELECTION 15 /* at least this long without a leader before standing */
#define BEAT     3  /* between a leader's messages */
#define RETRY    10 /* before sending something again */

#define BATCH        (512u * 1024u) /* bytes of entries in a message */
#define PIECE        (256u * 1024u) /* of a snapshot */
#define SNAPSHOT_MAX (1u << 30)

enum role {
    FOLLOWER,
    ASKING, /* whether others would vote for us */
    CANDIDATE,
    LEADER
};

/* What we know of another master. */
typedef struct {
    char     id[AT_ID_MAX + 1];
    int      voted;     /* for us */
    uint64_t seen;      /* when it last sent something */
    uint64_t match;     /* it has our entries up to here */
    uint64_t next;      /* the next one to send it */
    int      busy;      /* we are waiting for an answer */
    uint64_t busy_from; /* since when */
    uint64_t sent;      /* the last entry we sent */
    /* The snapshot we are sending it, if any. */
    at_buf   snapshot;
    uint64_t snapshot_index, snapshot_term;
    size_t   offset; /* it has received this much */
} peer;

struct at_raft {
    char         id[AT_ID_MAX + 1];
    at_raft_host host;
    void        *ctx;

    /* Stored by the host. */
    uint64_t        term;
    char            vote[AT_ID_MAX + 1]; /* in this term, or "" */
    at_raft_log     log;
    at_raft_members base_list; /* as of the log's base */

    at_raft_members list; /* as of the log's last entry */
    uint64_t        list_index;
    peer            peers[AT_MAX_MASTERS]; /* in the order of the list, including ourselves */

    enum role role;
    char      leader[AT_ID_MAX + 1]; /* or "" */
    uint64_t  commit, applied;
    uint64_t  stored; /* our own entries are on disk up to here */
    uint64_t  first;  /* a leader's first entry in its term */

    uint64_t now;     /* in ticks */
    uint64_t heard;   /* when the leader last sent something */
    uint64_t since;   /* when we started waiting for an election */
    uint64_t timeout; /* how long to wait */
    uint64_t beat;    /* when to send the next heartbeat */

    /* The snapshot we are receiving, if any. */
    at_buf   incoming;
    uint64_t incoming_index;
    int      told_lost;
};

/* ---- the list of masters ---- */

/**
 * Finds a master in a list.
 * @param l   the list
 * @param id  its ID
 * @return    its place, or -1
 */
static int find(const at_raft_members *l, const char *id) {
    for (size_t i = 0; i < l->n; i++) {
        if (strcmp(l->members[i].id, id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/**
 * Reads a list of masters.
 * @param l     set to the list, if it is valid
 * @param data  the encoded list
 * @param len   its length
 * @return      nonzero if it is valid
 */
static int read_list(at_raft_members *l, const uint8_t *data, size_t len) {
    at_arena       arena = { 0 };
    at_master_list m;
    int            ok = at_decode_master_list(&arena, data, len, &m) == AT_OK && m.nmasters && m.cluster;

    /* The list keeps copies: what was decoded goes with the arena. */
    if (ok) {
        memset(l, 0, sizeof *l);
        l->cluster = m.cluster;
        l->n       = m.nmasters;

        for (size_t i = 0; i < l->n; i++) {
            at_raft_member *to = &l->members[i];
            snprintf(to->id, sizeof to->id, "%s", m.masters[i].id);
            snprintf(to->addr, sizeof to->addr, "%s", m.masters[i].addr);
            snprintf(to->api, sizeof to->api, "%s", m.masters[i].api);
            to->voter = m.masters[i].voter;
        }
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Encodes a list of masters.
 * @param l    the list
 * @param out  set to the result
 */
static void write_list(const at_raft_members *l, at_buf *out) {
    at_master items[AT_MAX_MASTERS] = { 0 };
    for (size_t i = 0; i < l->n; i++) {
        items[i].id    = l->members[i].id;
        items[i].addr  = l->members[i].addr;
        items[i].api   = l->members[i].api;
        items[i].voter = (uint8_t)l->members[i].voter;
    }

    at_master_list m = { l->cluster, items, (uint32_t)l->n };
    if (at_encode_master_list(out, &m) != AT_OK) {
        at_die("cannot encode the list of masters");
    }
}

/**
 * Works out the list of masters as of some entry: the last one at or before it.
 * @param r      the raft
 * @param index  the entry
 * @param l      set to the list
 * @return       the number of the entry it is in
 */
static uint64_t list_at(const at_raft *r, uint64_t index, at_raft_members *l) {
    for (uint64_t i = index; i > r->log.base; i--) {
        const at_entry *e = at_raft_log_get(&r->log, i);
        if (e && e->kind == AT_ENTRY_MASTERS && read_list(l, e->data, e->len)) {
            return i;
        }
    }
    *l = r->base_list;
    return r->log.base;
}

/**
 * Starts using the last list in the log. What we know of masters that are in
 * both the old and the new one is kept.
 * @param r  the raft
 */
static void use_list(at_raft *r) {
    peer   old[AT_MAX_MASTERS];
    size_t nold = r->list.n;
    memcpy(old, r->peers, sizeof old);
    memset(r->peers, 0, sizeof r->peers);
    r->list_index = list_at(r, at_raft_log_last(&r->log), &r->list);

    for (size_t i = 0; i < r->list.n; i++) {
        peer *p = &r->peers[i];
        p->seen = r->now;
        p->next = at_raft_log_last(&r->log);
        memcpy(p->id, r->list.members[i].id, sizeof p->id);

        /* What we knew of it before is kept. */
        for (size_t k = 0; k < nold; k++) {
            if (strcmp(old[k].id, p->id) != 0) {
                continue;
            }
            *p = old[k];
            memset(&old[k], 0, sizeof old[k]);
        }
    }

    /* What is left is of masters that are not in the list any more. */
    for (size_t k = 0; k < nold; k++) {
        at_buf_free(&old[k].snapshot);
    }
}

/**
 * Checks whether a place in the list is our own.
 * @param r  the raft
 * @param i  the place
 * @return   nonzero if it is
 */
static int is_self(const at_raft *r, size_t i) {
    return strcmp(r->peers[i].id, r->id) == 0;
}

/**
 * Tells how many votes are needed.
 * @param l  the list
 * @return   more than half of them
 */
static size_t majority(const at_raft_members *l) {
    size_t voters = 0;
    for (size_t i = 0; i < l->n; i++) {
        voters += l->members[i].voter != 0;
    }
    return voters / 2 + 1;
}

/**
 * Checks whether a majority of a list is here: ourselves, and those who have
 * sent something lately.
 * @param r  the raft
 * @param l  the list
 * @return   nonzero if so
 */
static int reaches_majority(const at_raft *r, const at_raft_members *l) {
    size_t n = 0;
    for (size_t i = 0; i < l->n; i++) {
        n += l->members[i].voter && at_raft_heard(r, l->members[i].id);
    }
    return n >= majority(l);
}

/* ---- small steps ---- */

/**
 * Starts a message. One that comes from our term, unless that is changed.
 * @param r     the raft
 * @param kind  the kind of message
 * @param to    whom it is for
 * @return      the message
 */
static at_raft_message message(const at_raft *r, int kind, const char *to) {
    at_raft_message m = { 0 };
    m.kind            = (uint8_t)kind;
    m.to              = to;
    m.cluster         = r->list.cluster;
    m.term            = r->term;
    return m;
}

/**
 * Sends a message.
 * @param r  the raft
 * @param m  the message
 */
static void send_message(const at_raft *r, const at_raft_message *m) {
    r->host.send(m, r->ctx);
}

/**
 * Sets the term, and whom we vote for in it.
 * @param r     the raft
 * @param term  the term
 * @param vote  whom we vote for, or ""
 */
static void set_vote(at_raft *r, uint64_t term, const char *vote) {
    r->term = term;
    snprintf(r->vote, sizeof r->vote, "%s", vote);
    r->host.store_vote(term, r->vote, r->ctx);
}

/**
 * Starts waiting, for a random time, for a leader to show up.
 * @param r  the raft
 */
static void wait_for_leader(at_raft *r) {
    r->since   = r->now;
    r->timeout = ELECTION + r->host.random(r->ctx) % (ELECTION + 1);
}

/**
 * Becomes a follower.
 * @param r       the raft
 * @param term    the term, ours or a higher one
 * @param leader  the leader, or "" if it is not known
 */
static void follow(at_raft *r, uint64_t term, const char *leader) {
    /* In a new term we have not voted yet, and a snapshot that we were
     * receiving is dropped. */
    if (term > r->term) {
        set_vote(r, term, "");
        at_buf_free(&r->incoming);
    }

    /* A follower sends no snapshots. */
    for (size_t i = 0; i < r->list.n; i++) {
        at_buf_free(&r->peers[i].snapshot);
    }

    if (r->role == LEADER) {
        wait_for_leader(r);
    }
    r->role = FOLLOWER;
    snprintf(r->leader, sizeof r->leader, "%s", leader);
}

/**
 * Checks whether there is a leader, as far as we know.
 * @param r  the raft
 * @return   nonzero if there is
 */
static int has_leader(const at_raft *r) {
    return r->role == LEADER || (*r->leader && r->now - r->heard < ELECTION);
}

/**
 * Applies the entries that have been committed. A leader that finds that it
 * has been removed steps down.
 * @param r  the raft
 */
static void apply(at_raft *r) {
    while (r->applied < r->commit) {
        const at_entry *e = at_raft_log_get(&r->log, ++r->applied);
        r->host.apply(r->applied, e, r->ctx);
    }
    if (r->role == LEADER && r->list_index <= r->commit && find(&r->list, r->id) < 0) {
        follow(r, r->term, "");
    }
}

/**
 * Adds an entry to our own log.
 * @param r  the raft
 * @param e  the entry
 * @return   its number
 */
static uint64_t add_entry(at_raft *r, const at_entry *e) {
    at_raft_log_add(&r->log, e);
    uint64_t index = at_raft_log_last(&r->log);
    r->host.store_entry(index, e, r->ctx);
    return index;
}

/* ---- leading: sending entries ---- */

/**
 * Sends the next piece of a snapshot.
 * @param r  the raft
 * @param p  the master it is for
 * @param m  a message for it
 */
static void send_piece(const at_raft *r, peer *p, at_raft_message *m) {
    size_t left = p->snapshot.len - p->offset;
    m->kind     = AT_RAFT_SNAPSHOT;
    m->index    = p->snapshot_index;
    m->log_term = p->snapshot_term;

    /* The piece starts after what the master has received, and is at most
     * PIECE long. */
    m->offset = p->offset;
    m->total  = p->snapshot.len;
    m->data   = p->snapshot.data + p->offset;
    m->len    = (uint32_t)(left < PIECE ? left : PIECE);
    send_message(r, m);
}

/**
 * Makes a snapshot to send to a master. It starts with the list of masters.
 * @param r  the raft
 * @param p  the master
 */
static void make_snapshot(const at_raft *r, peer *p) {
    at_raft_members list;
    at_buf          b = { 0 };
    uint8_t         len[2];
    list_at(r, r->applied, &list);
    write_list(&list, &b);
    len[0] = (uint8_t)(b.len >> 8);
    len[1] = (uint8_t)b.len;

    p->snapshot.len = 0;
    at_buf_add(&p->snapshot, len, sizeof len);
    at_buf_add(&p->snapshot, b.data, b.len);
    r->host.save(&p->snapshot, r->ctx);
    at_buf_free(&b);
    p->snapshot_index = r->applied;
    p->snapshot_term  = at_raft_log_term(&r->log, r->applied);
    p->offset         = 0;
}

/**
 * Sends a master the entries it needs next.
 * @param r  the raft
 * @param p  the master
 * @param m  a message for it
 */
static void send_entries(const at_raft *r, peer *p, at_raft_message *m) {
    size_t size = 0;
    m->index    = p->next - 1;
    m->log_term = at_raft_log_term(&r->log, m->index);
    m->entries  = &r->log.items[p->next - r->log.base - 1];

    /* As many as fit in BATCH, up to AT_MAX_ENTRIES; the first always goes. */
    while (p->next + m->nentries <= at_raft_log_last(&r->log) && m->nentries < AT_MAX_ENTRIES) {
        size += m->entries[m->nentries].len + 32u;
        if (m->nentries && size > BATCH) {
            break;
        }
        m->nentries++;
    }
    p->sent = m->index + m->nentries;
    send_message(r, m);
}

/**
 * Checks whether a master has no entries at all. It must not see old lists of
 * masters: in one of those it may have had a vote, before it was removed, and
 * it would believe that. So it starts with a snapshot, and not before we have
 * applied the list that it is in now.
 * @param p  the master
 * @return   nonzero if so
 */
static int is_new(const peer *p) {
    return p->next == 1;
}

/**
 * Checks whether there is something to send to a master.
 * @param r  the raft
 * @param p  the master
 * @return   nonzero if there is
 */
static int is_behind(const at_raft *r, const peer *p) {
    if (is_new(p) && r->list_index > r->applied) {
        return 0;
    }
    return p->snapshot.data || p->next <= at_raft_log_last(&r->log);
}

/**
 * Sends a master what it needs, unless we are still waiting for an answer.
 * @param r      the raft
 * @param p      the master
 * @param voter  nonzero if it has a vote
 * @param beat   nonzero to send it something in any case
 */
static void send_to(const at_raft *r, peer *p, int voter, int beat) {
    at_raft_message m = message(r, AT_RAFT_APPEND, p->id);
    m.commit          = r->commit;
    m.voter           = (uint8_t)voter;

    /* With nothing to send, or while we wait for an answer, it gets a
     * heartbeat if one is due. */
    if (!is_behind(r, p) || p->busy) {
        if (beat) {
            m.log_term = at_raft_log_term(&r->log, p->match);
            m.index    = m.log_term ? p->match : 0;
            send_message(r, &m);
        }
        return;
    }

    /* From now on we wait for its answer. A master that is new, or needs
     * entries that are no longer in the log, gets a snapshot. */
    p->busy      = 1;
    p->busy_from = r->now;
    if (!p->snapshot.data && (is_new(p) || p->next <= r->log.base)) {
        make_snapshot(r, p);
        p->sent = p->snapshot_index;
    }

    if (p->snapshot.data) {
        send_piece(r, p, &m);
    } else {
        send_entries(r, p, &m);
    }
}

/**
 * Sends all masters what they need.
 * @param r     the raft
 * @param beat  nonzero to send them something in any case
 */
static void send_to_all(at_raft *r, int beat) {
    for (size_t i = 0; i < r->list.n; i++) {
        peer *p = &r->peers[i];
        if (is_self(r, i)) {
            continue;
        }
        if (p->busy && r->now - p->busy_from >= RETRY) {
            p->busy = 0;
        }
        send_to(r, p, r->list.members[i].voter, beat);
    }
}

/**
 * Commits the entries that a majority has. Those of earlier terms are
 * committed only along with one of our own: a majority that has one is no
 * guarantee that it cannot be replaced (Raft, section 5.4.2).
 * @param r  the raft
 */
static void commit(at_raft *r) {
    size_t need = majority(&r->list);
    for (uint64_t n = at_raft_log_last(&r->log); n > r->commit && at_raft_log_term(&r->log, n) == r->term; n--) {
        /* The voters that have it; we have it once it is on our disk. */
        size_t have = 0;
        for (size_t i = 0; i < r->list.n; i++) {
            have += r->list.members[i].voter && (is_self(r, i) ? r->stored : r->peers[i].match) >= n;
        }

        if (have >= need) {
            r->commit = n;
            apply(r);
            return;
        }
    }
}

/**
 * Adds an entry to the log, as the leader.
 * @param r     the raft
 * @param kind  the kind of entry
 * @param data  its data
 * @param len   length of the data
 * @return      its number
 */
static uint64_t lead_with(at_raft *r, int kind, const uint8_t *data, size_t len) {
    at_entry e     = { r->term, (uint8_t)kind, data, (uint32_t)len };
    uint64_t index = add_entry(r, &e);
    if (kind == AT_ENTRY_MASTERS) {
        use_list(r);
    }
    send_to_all(r, 0);
    return index;
}

/* ---- elections ---- */

/**
 * Becomes the leader.
 * @param r  the raft
 */
static void lead(at_raft *r) {
    r->role = LEADER;
    memcpy(r->leader, r->id, sizeof r->leader);

    /* We know nothing yet of what the others have. */
    for (size_t i = 0; i < r->list.n; i++) {
        peer *p = &r->peers[i];
        at_buf_free(&p->snapshot);
        p->seen  = r->now;
        p->match = 0;
        p->next  = at_raft_log_last(&r->log) + 1;
        p->busy  = 0;
        p->sent  = 0;
    }

    /* The term starts with an empty entry of its own, with which those of
     * earlier terms are committed (Raft, section 8). */
    r->beat  = r->now + BEAT;
    r->first = at_raft_log_last(&r->log) + 1;
    lead_with(r, AT_ENTRY_EMPTY, NULL, 0);
}

/**
 * Checks whether we have the votes of a majority.
 * @param r  the raft
 * @return   nonzero if so
 */
static int has_won(const at_raft *r) {
    size_t n = 0;
    for (size_t i = 0; i < r->list.n; i++) {
        n += r->list.members[i].voter && (is_self(r, i) || r->peers[i].voted);
    }
    return n >= majority(&r->list);
}

/**
 * Asks the others for their vote, or whether they would give it.
 * @param r     the raft
 * @param role  CANDIDATE or ASKING
 */
static void stand(at_raft *r, enum role role) {
    r->role    = role;
    *r->leader = '\0';
    wait_for_leader(r);
    if (role == CANDIDATE) {
        set_vote(r, r->term + 1, r->id);
    }

    for (size_t i = 0; i < r->list.n; i++) {
        r->peers[i].voted = 0;
        if (!r->list.members[i].voter || is_self(r, i)) {
            continue;
        }

        /* A candidate asks for votes in its new term; asking is about the
         * next one. */
        at_raft_message m = message(r, role == CANDIDATE ? AT_RAFT_VOTE : AT_RAFT_ASK, r->peers[i].id);
        m.term            = role == CANDIDATE ? r->term : r->term + 1;
        m.index           = at_raft_log_last(&r->log);
        m.log_term        = at_raft_log_term(&r->log, m.index);
        send_message(r, &m);
    }
}

/**
 * Goes on to the next step of the election if we have won this one.
 * @param r  the raft
 */
static void count_votes(at_raft *r) {
    if (r->role == ASKING && has_won(r)) {
        stand(r, CANDIDATE);
    }
    if (r->role == CANDIDATE && has_won(r)) {
        lead(r);
    }
}

/**
 * Answers a master that asks for our vote, or whether it would get it. It
 * does if its log is not behind ours.
 * @param r     the raft
 * @param from  the master
 * @param m     its message
 */
static void on_vote(at_raft *r, const char *from, const at_raft_message *m) {
    uint64_t        last = at_raft_log_last(&r->log), term = at_raft_log_term(&r->log, last);
    int             ask    = m->kind == AT_RAFT_ASK;
    at_raft_message answer = message(r, ask ? AT_RAFT_ASK_REPLY : AT_RAFT_VOTE_REPLY, from);
    answer.ok              = m->log_term > term || (m->log_term == term && m->index >= last);

    /* Asking changes nothing. A vote goes to one master in a term. */
    if (ask) {
        answer.ok   = answer.ok && m->term > r->term && !has_leader(r);
        answer.term = answer.ok ? m->term : r->term;
    } else {
        answer.ok = answer.ok && (!*r->vote || strcmp(r->vote, from) == 0);

        /* We note our vote, and give the candidate time to win before we
         * stand ourselves. */
        if (answer.ok && !*r->vote) {
            set_vote(r, r->term, from);
        }
        if (answer.ok) {
            wait_for_leader(r);
        }
    }
    send_message(r, &answer);
}

/* ---- following ---- */

/**
 * Takes over a leader's entries.
 * @param r  the raft
 * @param m  the leader's message, which follows on an entry that we have
 */
static void take_entries(at_raft *r, const at_raft_message *m) {
    int changed = 0;
    for (uint32_t i = 0; i < m->nentries; i++) {
        uint64_t index = m->index + 1 + i;
        if (index <= at_raft_log_last(&r->log) && at_raft_log_term(&r->log, index) == m->entries[i].term) {
            continue;
        }

        /* An entry of another term goes, with all after it, and what we
         * stored of them no longer counts. */
        if (index <= at_raft_log_last(&r->log)) {
            at_raft_log_cut(&r->log, index);
            r->stored = r->stored < index ? r->stored : index - 1;
            changed   = 1;
        }
        add_entry(r, &m->entries[i]);
        changed = changed || m->entries[i].kind == AT_ENTRY_MASTERS;
    }

    /* The list of masters may be another now. */
    if (changed) {
        use_list(r);
    }
}

/**
 * Finds where the leader might try next, when we do not have the entry it
 * wanted to follow on: before all that we have from the same term.
 * @param r      the raft
 * @param index  the number of that entry
 * @return       the number of the one to try
 */
static uint64_t guess(const at_raft *r, uint64_t index) {
    uint64_t last = at_raft_log_last(&r->log);
    if (index > last) {
        return last;
    }
    uint64_t term = at_raft_log_term(&r->log, index);
    while (index > r->commit && at_raft_log_term(&r->log, index) == term) {
        index--;
    }
    return index;
}

/**
 * Takes a leader's entries, which follow on one that we have, and applies
 * what it has committed of them.
 * @param r  the raft
 * @param m  the leader's message
 * @return   the number of the last entry that we have as the leader does
 */
static uint64_t take_append(at_raft *r, const at_raft_message *m) {
    uint64_t last = m->index, known;
    if (r->list.n) { /* else we need a snapshot first */
        take_entries(r, m);
        last += m->nentries;
    }

    known = m->commit < last ? m->commit : last;
    if (known > r->commit) {
        r->commit = known;
        apply(r);
    }
    return last;
}

/**
 * Handles entries, or a heartbeat, from the leader.
 * @param r     the raft
 * @param from  the leader
 * @param m     its message
 */
static void on_append(at_raft *r, const char *from, const at_raft_message *m) {
    at_raft_message answer = message(r, AT_RAFT_APPEND_REPLY, from);

    /* The entry that they follow on must be ours; if it is not, the leader
     * tries further back. */
    if (m->index < r->commit) {
        answer.ok    = 1; /* any leader has what is committed */
        answer.index = r->commit;
    } else if (m->index > at_raft_log_last(&r->log) || at_raft_log_term(&r->log, m->index) != m->log_term) {
        answer.index  = m->index;
        answer.offset = guess(r, m->index);
    } else {
        answer.ok    = 1;
        answer.index = take_append(r, m);
    }

    /* The entries may have brought a list of masters, with the cluster. */
    answer.cluster = r->list.cluster;
    send_message(r, &answer);
}

/**
 * Starts using a snapshot that has arrived.
 * @param r     the raft
 * @param term  the term of the last entry in it
 */
static void install(at_raft *r, uint64_t term) {
    const uint8_t *data = r->incoming.data;
    size_t         len = r->incoming.len, n = len >= 2 ? (size_t)data[0] << 8 | data[1] : 0;
    if (len < 2 || n > len - 2 || !read_list(&r->base_list, data + 2, n)) {
        r->host.tell("the leader sent a snapshot that is not valid", r->ctx);
        at_buf_free(&r->incoming);
        return;
    }

    r->host.restore(data + 2 + n, len - 2 - n, r->ctx);
    at_buf_free(&r->incoming);
    at_raft_log_trim(&r->log, r->incoming_index, term);
    r->commit = r->applied = r->incoming_index;
    r->stored              = r->log.base;
    use_list(r);
    r->host.store_all(r->ctx);
}

/**
 * Handles a piece of a snapshot from the leader.
 * @param r     the raft
 * @param from  the leader
 * @param m     its message
 */
static void on_snapshot(at_raft *r, const char *from, const at_raft_message *m) {
    if (m->index > r->commit) {
        if (m->offset == 0) {
            r->incoming.len   = 0;
            r->incoming_index = m->index;
        }
        if (m->index == r->incoming_index && m->offset == r->incoming.len && m->total <= SNAPSHOT_MAX) {
            at_buf_add(&r->incoming, m->data, m->len);
        }
        if (m->index == r->incoming_index && r->incoming.len == m->total) {
            install(r, m->log_term);
        }
    }

    int             done   = m->index <= r->commit;
    at_raft_message answer = message(r, done ? AT_RAFT_APPEND_REPLY : AT_RAFT_SNAPSHOT_REPLY, from);
    answer.ok              = 1;
    answer.index           = done ? r->commit : m->index;
    answer.offset          = m->index == r->incoming_index ? r->incoming.len : 0;
    send_message(r, &answer);
}

/* ---- leading: the others' answers ---- */

/**
 * Notes that a master has our entries up to one.
 * @param p      the master
 * @param index  the last entry that it has as we do
 */
static void note_match(peer *p, uint64_t index) {
    /* An answer that is not an old one ends the wait. */
    if (index > p->match || index >= p->sent) {
        p->busy = 0;
    }
    if (index > p->match) {
        p->match = index;
    }

    /* It needs what comes after; a snapshot that it has whole is done. */
    if (p->next <= p->match) {
        p->next = p->match + 1;
    }
    if (p->snapshot.data && p->match >= p->snapshot_index) {
        at_buf_free(&p->snapshot);
    }
}

/**
 * Moves back where a master's entries start, after it did not have the one
 * that they followed on; but not back into what it has.
 * @param p  the master
 * @param m  its answer: index is that entry, offset where to try next
 */
static void step_back(peer *p, const at_raft_message *m) {
    p->next = m->offset + 1 < m->index ? m->offset + 1 : m->index;
    if (p->next <= p->match) {
        p->next = p->match + 1;
    }
    p->busy = 0;
}

/**
 * Handles the answer to entries, or to a whole snapshot.
 * @param r  the raft
 * @param i  the place in the list of the master it is from
 * @param m  its message
 */
static void on_append_reply(at_raft *r, size_t i, const at_raft_message *m) {
    peer *p = &r->peers[i];
    if (m->ok && m->index <= at_raft_log_last(&r->log)) {
        note_match(p, m->index);
    } else if (!m->ok && p->busy && !p->snapshot.data && m->index == p->next - 1 && m->offset >= p->match) {
        step_back(p, m);
    }

    send_to(r, p, r->list.members[i].voter, 0);
    commit(r); /* last, since it may remove this master from the list */
}

/**
 * Handles the answer to a piece of a snapshot.
 * @param r      the raft
 * @param p      the master it is from
 * @param voter  nonzero if that has a vote
 * @param m      its message
 */
static void on_snapshot_reply(const at_raft *r, peer *p, int voter, const at_raft_message *m) {
    if (!p->snapshot.data || m->index != p->snapshot_index || m->offset > p->snapshot.len) {
        return;
    }
    p->offset = (size_t)m->offset;
    if (p->offset < p->snapshot.len) {
        p->busy = 0;
        send_to(r, p, voter, 0);
    }
}

/* ---- messages ---- */

/**
 * Tells a master that its term is over.
 * @param r     the raft
 * @param from  the master
 * @param m     its message
 */
static void refuse(const at_raft *r, const char *from, const at_raft_message *m) {
    static const uint8_t answers[] = {
        [AT_RAFT_ASK]      = AT_RAFT_ASK_REPLY,
        [AT_RAFT_VOTE]     = AT_RAFT_VOTE_REPLY,
        [AT_RAFT_APPEND]   = AT_RAFT_APPEND_REPLY,
        [AT_RAFT_SNAPSHOT] = AT_RAFT_APPEND_REPLY,
    };
    int kind = m->kind < sizeof answers ? answers[m->kind] : 0;
    if (!kind) {
        return;
    }

    at_raft_message answer = message(r, kind, from);
    send_message(r, &answer);
}

/**
 * Checks whether we may take part in what a message is about. As long as we
 * know nothing we only accept entries, and not if we are supposed to have a
 * vote: then we have forgotten what we promised.
 * @param r  the raft
 * @param m  the message
 * @return   nonzero if so
 */
static int may_take_part(at_raft *r, const at_raft_message *m) {
    if (r->list.n) {
        return !m->cluster || m->cluster == r->list.cluster;
    }
    if (m->kind != AT_RAFT_APPEND && m->kind != AT_RAFT_SNAPSHOT) {
        return 0;
    }
    if (m->voter && !r->told_lost) {
        r->told_lost = 1;
        r->host.tell("this master has a vote, but its journal is gone; it takes part again once the leader has taken that away", r->ctx);
    }
    return !m->voter;
}

/**
 * Takes over the term of a message, if it is higher than ours.
 * @param r  the raft
 * @param m  the message
 * @return   0 if the message is to be ignored
 */
static int take_term(at_raft *r, const at_raft_message *m) {
    if (m->term <= r->term || m->kind == AT_RAFT_ASK || (m->kind == AT_RAFT_ASK_REPLY && m->ok)) {
        return 1;
    }
    /* Whoever wants to be leader while there is one was cut off. */
    if (m->kind == AT_RAFT_VOTE && has_leader(r)) {
        return 0;
    }
    follow(r, m->term, "");
    return 1;
}

/**
 * Handles a message from another master, now that the term is right.
 * @param r     the raft
 * @param from  the master
 * @param i     its place in the list, or -1
 * @param m     the message
 */
static void handle(at_raft *r, const char *from, int i, const at_raft_message *m) {
    int is_reply = i >= 0 && (m->kind == AT_RAFT_ASK_REPLY || m->kind == AT_RAFT_VOTE_REPLY);
    if (m->kind == AT_RAFT_ASK || m->kind == AT_RAFT_VOTE) {
        on_vote(r, from, m);
        return;
    }

    /* Entries or a snapshot come from the leader of this term: we follow it. */
    if ((m->kind == AT_RAFT_APPEND || m->kind == AT_RAFT_SNAPSHOT) && r->role != LEADER) {
        follow(r, r->term, from);
        r->heard = r->now;
        wait_for_leader(r);
        if (m->kind == AT_RAFT_APPEND) {
            on_append(r, from, m);
        } else {
            on_snapshot(r, from, m);
        }
        return;
    }

    /* A vote, or the promise of one, counts if it is for the round we are in. */
    if (is_reply && m->ok && r->role == (m->kind == AT_RAFT_ASK_REPLY ? ASKING : CANDIDATE)) {
        r->peers[i].voted = m->term == (r->role == ASKING ? r->term + 1 : r->term);
        count_votes(r);
        return;
    }

    if (i >= 0 && r->role == LEADER && m->kind == AT_RAFT_APPEND_REPLY) {
        on_append_reply(r, (size_t)i, m);
        return;
    }
    if (i >= 0 && r->role == LEADER && m->kind == AT_RAFT_SNAPSHOT_REPLY) {
        on_snapshot_reply(r, &r->peers[i], r->list.members[i].voter, m);
    }
}

/**
 * Handles a message from another master.
 * @param r     the raft
 * @param from  the master's ID
 * @param m     the message
 */
void at_raft_receive(at_raft *r, const char *from, const at_raft_message *m) {
    if (strcmp(m->to, r->id) != 0 || !may_take_part(r, m)) {
        return;
    }
    int i = find(&r->list, from);
    if (i >= 0) {
        r->peers[i].seen = r->now;
    }

    if (m->term < r->term) {
        refuse(r, from, m);
    } else if (take_term(r, m)) {
        handle(r, from, i, m);
    }
}

/* ---- time ---- */

/**
 * Gives a vote to a master that has caught up, one at a time.
 * @param r  the raft
 */
static void promote(at_raft *r) {
    if (!at_raft_leading(r) || r->list_index > r->commit) {
        return;
    }

    for (size_t i = 0; i < r->list.n; i++) {
        const peer *p = &r->peers[i];
        if (r->list.members[i].voter || p->match < r->commit || !at_raft_heard(r, p->id)) {
            continue;
        }

        /* The first that qualifies gets its vote in a new list. */
        at_raft_members list  = r->list;
        at_buf          b     = { 0 };
        list.members[i].voter = 1;
        write_list(&list, &b);
        lead_with(r, AT_ENTRY_MASTERS, b.data, b.len);
        at_buf_free(&b);
        return;
    }
}

/**
 * Checks whether we may become the leader: if we have a vote. But one that
 * was removed may also be needed: until that is committed the others may not
 * know of it, and cannot do without us (Ongaro's thesis, section 4.2.2).
 * @param r  the raft
 * @return   nonzero if so
 */
static int can_stand(const at_raft *r) {
    int i = find(&r->list, r->id);
    return i >= 0 ? r->list.members[i].voter : r->list.n && r->list_index > r->commit;
}

/**
 * Notes, as the leader, that time has passed.
 * @param r  the raft
 */
static void tick_leader(at_raft *r) {
    /* A leader that does not reach a majority steps down. */
    if (!reaches_majority(r, &r->list)) {
        follow(r, r->term, "");
        return;
    }
    if (r->now < r->beat) {
        return;
    }

    /* Every BEAT ticks the others hear from us, and a master that has caught
     * up may get a vote. */
    r->beat = r->now + BEAT;
    send_to_all(r, 1);
    promote(r);
}

/**
 * Notes that time has passed: AT_RAFT_TICK_MS.
 * @param r  the raft
 */
void at_raft_tick(at_raft *r) {
    r->now++;
    if (r->role == LEADER) {
        tick_leader(r);
        return;
    }

    /* Without a leader for long enough we stand; at once if ours is the only
     * vote. */
    int i = find(&r->list, r->id), alone = i >= 0 && majority(&r->list) == 1;
    if (can_stand(r) && (alone || r->now - r->since >= r->timeout)) {
        stand(r, ASKING);
        count_votes(r);
    }
}

/**
 * Notes that an entry is on disk, with all that came before it.
 * @param r      the raft
 * @param index  its number
 * @param term   its term; it may have been replaced since
 */
void at_raft_stored(at_raft *r, uint64_t index, uint64_t term) {
    if (index <= r->stored || index > at_raft_log_last(&r->log) || at_raft_log_term(&r->log, index) != term) {
        return;
    }
    r->stored = index;
    if (r->role == LEADER) {
        commit(r);
    }
}

/* ---- what the host wants ---- */

/**
 * Adds a record to the log. It is applied once it is committed, which may
 * never happen if we stop leading.
 * @param r     the raft
 * @param data  the record
 * @param len   its length
 * @return      the number of its entry, or 0 if we are not leading
 */
uint64_t at_raft_propose(at_raft *r, const uint8_t *data, size_t len) {
    return at_raft_leading(r) ? lead_with(r, AT_ENTRY_RECORD, data, len) : 0;
}

/**
 * Checks whether the list of masters can be changed now.
 * @param r  the raft
 * @return   NULL, or why not
 */
static const char *can_change(const at_raft *r) {
    if (!at_raft_leading(r)) {
        return "this master is not the leader";
    }
    return r->list_index > r->commit ? "another change is in progress; try again" : NULL;
}

/**
 * Starts using another list of masters.
 * @param r     the raft
 * @param list  the list
 * @return      the number of its entry
 */
static uint64_t change(at_raft *r, const at_raft_members *list) {
    at_buf b = { 0 };
    write_list(list, &b);
    uint64_t index = lead_with(r, AT_ENTRY_MASTERS, b.data, b.len);
    at_buf_free(&b);
    return index;
}

/**
 * Adds a master, which gets a vote once it has caught up.
 * @param r      the raft
 * @param id     its ID
 * @param addr   its address
 * @param api    where managers reach it
 * @param index  set to the number of the entry
 * @return       NULL, or why it cannot be done
 */
const char *at_raft_add(at_raft *r, const char *id, const char *addr, const char *api, uint64_t *index) {
    const char *why = can_change(r);
    if (why) {
        return why;
    }
    if (find(&r->list, id) >= 0) {
        return "there is already a master with that name";
    }
    if (r->list.n == AT_MAX_MASTERS) {
        return "there are too many masters";
    }

    at_raft_members list = r->list;
    at_raft_member *m    = &list.members[list.n++];
    memset(m, 0, sizeof *m);
    snprintf(m->id, sizeof m->id, "%s", id);
    snprintf(m->addr, sizeof m->addr, "%s", addr);
    snprintf(m->api, sizeof m->api, "%s", api);
    *index = change(r, &list);
    return NULL;
}

/**
 * Forgets what a master has told us that it has: it has lost its journal.
 * @param p     what we know of it
 * @param next  the next entry to send it
 */
static void forget_progress(peer *p, uint64_t next) {
    at_buf_free(&p->snapshot);
    p->match          = 0;
    p->next           = next;
    p->busy           = 0;
    p->sent           = 0;
    p->snapshot_index = 0;
    p->offset         = 0;
}

/**
 * Lets a member that has lost its journal take part again, at an address that
 * may have changed. It loses its vote until it has caught up once more, as a
 * new master: with its journal it lost what it had promised. One that has no
 * vote and has told us of nothing yet is still being caught up, which goes on.
 * @param r      the raft
 * @param id     its ID
 * @param addr   its address
 * @param api    where managers reach it
 * @param index  set to the number of the entry, or 0 if none was needed
 * @return       NULL, or why it cannot be done
 */
const char *at_raft_rejoin(at_raft *r, const char *id, const char *addr, const char *api, uint64_t *index) {
    const char *why = can_change(r);
    if (why) {
        return why;
    }
    int i = find(&r->list, id);
    if (i < 0 || is_self(r, (size_t)i)) {
        return i < 0 ? "there is no master with that name" : "that is this master";
    }

    *index                      = 0;
    const at_raft_member *m     = &r->list.members[i];
    int                   moved = strcmp(m->addr, addr) != 0 || strcmp(m->api, api) != 0;
    if (!m->voter && !moved && !r->peers[i].match) {
        return NULL;
    }
    forget_progress(&r->peers[i], at_raft_log_last(&r->log) + 1);
    if (!m->voter && !moved) {
        return NULL;
    }

    at_raft_members list  = r->list;
    list.members[i].voter = 0;
    snprintf(list.members[i].addr, sizeof list.members[i].addr, "%s", addr);
    snprintf(list.members[i].api, sizeof list.members[i].api, "%s", api);
    *index = change(r, &list);
    return NULL;
}

/**
 * Changes where managers reach a master, which it has told us.
 * @param r      the raft
 * @param id     its ID
 * @param api    the address
 * @param index  set to the number of the entry, or 0 if none was needed
 * @return       NULL, or why it cannot be done
 */
const char *at_raft_set_api(at_raft *r, const char *id, const char *api, uint64_t *index) {
    *index = 0;
    int i  = find(&r->list, id);
    if (i < 0) {
        return "there is no master with that name";
    }
    if (strcmp(r->list.members[i].api, api) == 0) {
        return NULL;
    }

    const char *why = can_change(r);
    if (why) {
        return why;
    }
    at_raft_members list = r->list;
    snprintf(list.members[i].api, sizeof list.members[i].api, "%s", api);
    *index = change(r, &list);
    return NULL;
}

/**
 * Removes a master.
 * @param r      the raft
 * @param id     its ID
 * @param index  set to the number of the entry
 * @return       NULL, or why it cannot be done
 */
const char *at_raft_remove(at_raft *r, const char *id, uint64_t *index) {
    const char *why = can_change(r);
    if (why) {
        return why;
    }
    int i = find(&r->list, id);
    if (i < 0) {
        return "there is no master with that name";
    }

    at_raft_members list = r->list;
    list.n--;
    memmove(&list.members[i], &list.members[i + 1], (list.n - (size_t)i) * sizeof *list.members);
    if (!reaches_majority(r, &list)) {
        return "too few of the masters that remain can be reached";
    }
    *index = change(r, &list);
    return NULL;
}

/* ---- loading and saving ---- */

/**
 * Creates a raft that knows nothing yet.
 * @param id    our ID
 * @param host  the callbacks, which are copied
 * @param ctx   passed to them
 * @return      the raft
 */
at_raft *at_raft_create(const char *id, const at_raft_host *host, void *ctx) {
    at_raft *r = at_xcalloc(1, sizeof *r);
    r->host    = *host;
    r->ctx     = ctx;
    snprintf(r->id, sizeof r->id, "%s", id);
    wait_for_leader(r);
    return r;
}

/**
 * Frees a raft.
 * @param r  the raft, or NULL
 */
void at_raft_free(at_raft *r) {
    if (!r) {
        return;
    }
    for (size_t i = 0; i < r->list.n; i++) {
        at_buf_free(&r->peers[i].snapshot);
    }
    at_raft_log_cut(&r->log, r->log.base + 1);
    free(r->log.items);
    at_buf_free(&r->incoming);
    free(r);
}

/**
 * Loads a vote that was stored. After a crash an old one may come after a new
 * one, but does not replace it.
 * @param r     the raft
 * @param term  the term
 * @param vote  whom we voted for, or ""
 */
void at_raft_load_vote(at_raft *r, uint64_t term, const char *vote) {
    if (term > r->term || (term == r->term && *vote)) {
        r->term = term;
        snprintf(r->vote, sizeof r->vote, "%s", vote);
    }
}

/**
 * Loads what was stored about a snapshot.
 * @param r        the raft
 * @param index    the last entry in it
 * @param term     the term of that entry
 * @param members  the list of masters, encoded
 * @param len      its length
 * @return         nonzero if it is valid
 */
int at_raft_load_snapshot(at_raft *r, uint64_t index, uint64_t term, const uint8_t *members, size_t len) {
    if (!read_list(&r->base_list, members, len)) {
        return 0;
    }
    at_raft_log_trim(&r->log, index, term);
    r->commit = r->applied = r->stored = index;
    use_list(r);
    return 1;
}

/**
 * Loads an entry that was stored.
 * @param r      the raft
 * @param index  its number
 * @param e      the entry
 * @return       nonzero if it is valid
 */
int at_raft_load_entry(at_raft *r, uint64_t index, const at_entry *e) {
    if (index <= r->log.base) {
        return 1; /* part of the snapshot */
    }
    if (index > at_raft_log_last(&r->log) + 1) {
        return 0;
    }

    /* An entry that is there already is replaced, with all after it. */
    int cut = index <= at_raft_log_last(&r->log);
    at_raft_log_cut(&r->log, index);
    at_raft_log_add(&r->log, e);
    r->stored = index;
    if (cut || e->kind == AT_ENTRY_MASTERS) {
        use_list(r);
    }
    return 1;
}

/**
 * Makes a list of masters with only us in it.
 * @param r        the raft
 * @param list     set to the list
 * @param cluster  the cluster's number
 * @param addr     our address
 * @param api      where managers reach us
 */
static void only_us(const at_raft *r, at_raft_members *list, uint64_t cluster, const char *addr, const char *api) {
    memset(list, 0, sizeof *list);
    list->cluster          = cluster;
    list->n                = 1;
    list->members[0].voter = 1;
    snprintf(list->members[0].id, sizeof list->members[0].id, "%s", r->id);
    snprintf(list->members[0].addr, sizeof list->members[0].addr, "%s", addr);
    snprintf(list->members[0].api, sizeof list->members[0].api, "%s", api);
}

/**
 * Starts a new cluster, of which we are the only master.
 * @param r        the raft, which must know nothing
 * @param cluster  a random number
 * @param addr     our address
 * @param api      where managers reach us
 */
void at_raft_init(at_raft *r, uint64_t cluster, const char *addr, const char *api) {
    at_raft_members list;
    at_buf          b = { 0 };
    only_us(r, &list, cluster ? cluster : 1, addr, api);

    write_list(&list, &b);
    set_vote(r, 1, "");
    at_entry e = { 1, AT_ENTRY_MASTERS, b.data, (uint32_t)b.len };
    add_entry(r, &e);
    at_buf_free(&b);
    use_list(r);
}

/**
 * Starts another cluster, of which we are the only master, from the state as
 * it is: after the last entry that was applied. What came after that is
 * dropped. The cluster's first entry is stored with everything else, in one
 * go, so that it is there or the cluster is not. See docs/recovery.md.
 * @param r        the raft
 * @param cluster  the new cluster's number
 * @param addr     our address
 * @param api      where managers reach us
 * @param data     the record that is its first entry
 * @param len      its length
 */
void at_raft_restart(at_raft *r, uint64_t cluster, const char *addr, const char *api, const uint8_t *data, size_t len) {
    at_raft_members list;
    only_us(r, &list, cluster, addr, api);

    /* The state is a snapshot of the new cluster, in a new term. */
    uint64_t base = r->applied, term = r->term + 1;
    at_raft_log_cut(&r->log, r->log.base + 1);
    at_raft_log_trim(&r->log, base, term);
    r->base_list = list;
    r->term      = term;
    r->vote[0]   = '\0';
    r->commit = r->stored = base;
    at_buf_free(&r->incoming);

    at_entry e = { term, AT_ENTRY_RECORD, data, (uint32_t)len };
    at_raft_log_add(&r->log, &e);
    r->role      = FOLLOWER;
    r->leader[0] = '\0';
    wait_for_leader(r);
    use_list(r);
    r->host.store_all(r->ctx);
}

/**
 * Tells what to store instead of everything stored so far.
 * @param r  the raft
 * @param s  set to what to store
 */
void at_raft_save(const at_raft *r, at_raft_saved *s) {
    at_raft_members list;
    memset(s, 0, sizeof *s);
    s->term       = r->term;
    s->vote       = r->vote;
    s->index      = r->applied;
    s->index_term = at_raft_log_term(&r->log, r->applied);
    s->last       = at_raft_log_last(&r->log);

    /* The list of masters as of the last entry that was applied. */
    list_at(r, r->applied, &list);
    if (list.n) {
        write_list(&list, &s->members);
    }
}

/**
 * Returns an entry.
 * @param r      the raft
 * @param index  its number
 * @return       the entry, or NULL
 */
const at_entry *at_raft_entry(const at_raft *r, uint64_t index) {
    return at_raft_log_get(&r->log, index);
}

/**
 * Drops entries that have been applied, but not the last ones: others may
 * still need those.
 * @param r     the raft
 * @param keep  how many to keep
 */
void at_raft_trim(at_raft *r, uint64_t keep) {
    uint64_t index = r->applied > keep ? r->applied - keep : 0;
    if (index > r->log.base) {
        at_raft_members list;
        list_at(r, index, &list);
        r->base_list = list;
        at_raft_log_trim(&r->log, index, at_raft_log_term(&r->log, index));
    }
}

/* ---- looking ---- */

/**
 * Checks whether we are the leader, and know all that has been committed.
 * @param r  the raft
 * @return   nonzero if so
 */
int at_raft_leading(const at_raft *r) {
    return r->role == LEADER && r->applied >= r->first;
}

/**
 * Checks whether we have been removed: the list of masters that has been
 * committed does not have us. One that is still in it, but knows no leader
 * for now, has not been removed.
 * @param r  the raft
 * @return   nonzero if so
 */
int at_raft_removed(const at_raft *r) {
    return r->list.n && r->list_index <= r->commit && find(&r->list, r->id) < 0;
}

/**
 * Checks, as the leader, whether a master of this cluster has been removed from
 * it. Only a committed list counts: a master that is being taken in is in the
 * newest one. One that asks to join a cluster for the first time says none.
 * @param r        the raft
 * @param id       the master
 * @param cluster  the cluster that it says it belongs to, or 0
 * @return         nonzero if so
 */
int at_raft_gone(const at_raft *r, const char *id, uint64_t cluster) {
    if (!at_raft_leading(r) || r->list_index > r->commit) {
        return 0;
    }
    return cluster && cluster == r->list.cluster && find(&r->list, id) < 0;
}

/**
 * Checks whether we are the leader.
 * @param r  the raft
 * @return   nonzero if so
 */
int at_raft_is_leader(const at_raft *r) {
    return r->role == LEADER;
}

/**
 * Tells who the leader is.
 * @param r  the raft
 * @return   its ID, or NULL if it is not known
 */
const char *at_raft_leader(const at_raft *r) {
    return has_leader(r) ? r->leader : NULL;
}

/**
 * Tells the term.
 * @param r  the raft
 * @return   the term
 */
uint64_t at_raft_term(const at_raft *r) {
    return r->term;
}

/**
 * Tells which entry was applied last.
 * @param r  the raft
 * @return   its number
 */
uint64_t at_raft_applied(const at_raft *r) {
    return r->applied;
}

/**
 * Tells who the masters are.
 * @param r  the raft
 * @return   the list
 */
const at_raft_members *at_raft_list(const at_raft *r) {
    return &r->list;
}

/**
 * Checks whether a master has sent something lately. We always have.
 * @param r   the raft
 * @param id  its ID
 * @return    nonzero if so
 */
int at_raft_heard(const at_raft *r, const char *id) {
    int i = find(&r->list, id);
    return strcmp(id, r->id) == 0 || (i >= 0 && r->now - r->peers[i].seen < ELECTION);
}
