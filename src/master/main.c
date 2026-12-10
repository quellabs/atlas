/* atlas-master: keeps the cluster state and decides on claims.
 *
 * Nothing changes the state directly. A change is appended to the journal; once
 * it is on disk, on_commit applies it and tells the peers concerned. Replaying
 * the journal at startup runs the same code with nobody connected. */
#include "atlas/session.h"
#include "core/cluster.h"
#include "core/util.h"
#include "master/journal.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

enum record {
    R_ADMIT = 2,   /* id; num = requested epoch; data = role, nonce */
    R_NODE_UP,     /* id; data = node_report */
    R_NODE_DOWN,   /* id */
    R_NODE_LOST,   /* id */
    R_TASK_STATUS, /* id = node; data = task_status */
    R_CLAIM,       /* id = owner; num = epoch; data = claim */
    R_TASK_STOP,   /* data = task_stop */
    R_SAVED        /* this and higher: a part of a snapshot, plus its at_saved_kind */
};

/* A little less than fits in a frame, so that its tasks fit in other messages. */
#define MAX_CLAIM (AT_FRAME_MAX_PAYLOAD - 4096u)

/* A connected peer. */
typedef struct link {
    struct link *next;
    at_peer     *peer;
    int          role;
    uint64_t     nonce;    /* matches a pending peer to its R_ADMIT */
    int          reported; /* agent: sent its node report */
    int          watching;
} link;

static at_net     *net;
static at_journal *journal;
static at_cluster *cluster;
static link       *links;
static uint64_t    last_nonce;
static uint64_t    lost_ms      = 60000;
static size_t      compact_size = 4u << 20;
static int         stopping;

/* ---- finding and telling peers ---- */

/**
 * Checks whether a peer has been accepted.
 *
 * @param l  the peer's link
 * @return   nonzero if it has
 */
static int is_accepted(const link *l) {
    return at_peer_epoch(l->peer) != 0;
}

/**
 * Finds the connected agent of a node.
 *
 * @param node  the node's ID
 * @return      its link, or NULL
 */
static link *find_agent(const char *node) {
    for (link *l = links; l; l = l->next) {
        if (l->role == AT_ROLE_AGENT && is_accepted(l) && strcmp(at_peer_id(l->peer), node) == 0) {
            return l;
        }
    }
    return NULL;
}

/**
 * Tells a task's agent to start it, if the agent is connected.
 *
 * @param t  the task
 */
static void send_start(const at_cluster_task *t) {
    link  *l = find_agent(t->node->id);
    at_buf b = { 0 };
    if (l && at_encode_task_start(&b, &t->spec) == AT_OK) {
        at_peer_send(l->peer, AT_MSG_TASK_START, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends an agent a message about a task, if the agent is connected.
 *
 * @param node      the node's ID
 * @param type      the message type
 * @param ref       the task
 * @param grace_ms  how long the task gets to stop
 */
static void send_ref(const char *node, uint16_t type, const at_task_ref *ref, uint32_t grace_ms) {
    link        *l = find_agent(node);
    at_task_stop m = { *ref, grace_ms };
    at_buf       b = { 0 };
    if (l && at_encode_task_stop(&b, &m) == AT_OK) {
        at_peer_send(l->peer, type, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells a task's agent to stop it, if the agent is connected.
 *
 * @param t  the task
 */
static void send_stop(const at_cluster_task *t) {
    at_task_ref ref = { t->spec.owner, t->spec.task.id };
    send_ref(t->node->id, AT_MSG_TASK_STOP, &ref, t->grace_ms);
}

/**
 * Encodes a node for watchers.
 *
 * @param b  the buffer
 * @param n  the node
 * @return   nonzero on success
 */
static int encode_node(at_buf *b, const at_node *n) {
    at_node_info m = {
        cluster->revision, n->id, n->status, n->os, n->arch, n->total, { (uint32_t)n->used_cpu, n->used_memory }
    };
    return at_encode_node_info(b, &m) == AT_OK;
}

/**
 * Encodes a task for watchers.
 *
 * @param b  the buffer
 * @param t  the task
 * @return   nonzero on success
 */
static int encode_task(at_buf *b, const at_cluster_task *t) {
    at_task_info m = {
        cluster->revision,
        { { t->spec.owner, t->spec.task.id }, t->state, t->exit_code, t->message },
        t->spec.task.group,
        t->node->id,
        t->spec.task.image,
        t->spec.task.resources
    };
    return at_encode_task_info(b, &m) == AT_OK;
}

/**
 * Sends a message to everyone who is watching.
 *
 * @param type  the message type
 * @param b     the message
 */
static void tell_watchers(uint16_t type, const at_buf *b) {
    for (link *l = links; l; l = l->next) {
        if (l->watching) {
            at_peer_send(l->peer, type, 0, b);
        }
    }
}

/**
 * Tells watchers about a node that has changed.
 *
 * @param n    the node
 * @param ctx  not used
 */
static void on_node_changed(const at_node *n, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_node(&b, n)) {
        tell_watchers(AT_MSG_NODE, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers about a task that has changed.
 *
 * @param t    the task
 * @param ctx  not used
 */
static void on_task_changed(const at_cluster_task *t, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_task(&b, t)) {
        tell_watchers(AT_MSG_TASK, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a new watcher everything there is.
 *
 * @param p  the peer
 */
static void send_snapshot(at_peer *p) {
    at_buf b = { 0 };
    for (size_t i = 0; i < cluster->nnodes; i++) {
        if (encode_node(&b, cluster->nodes[i])) {
            at_peer_send(p, AT_MSG_NODE, 0, &b);
        }
    }
    for (size_t i = 0; i < cluster->ntasks; i++) {
        if (encode_task(&b, cluster->tasks[i])) {
            at_peer_send(p, AT_MSG_TASK, 0, &b);
        }
    }
    at_synced m = { cluster->revision };
    if (at_encode_synced(&b, &m) == AT_OK) {
        at_peer_send(p, AT_MSG_SYNCED, 0, &b);
    }
    at_buf_free(&b);
}

/* ---- applying committed records ---- */

/**
 * Answers an agent that told us about a task, with what we want done with it.
 *
 * @param node  the node's ID
 * @param s     what the agent said
 */
static void answer_status(const char *node, const at_task_status *s) {
    const at_cluster_task *t = at_cluster_find_task(cluster, s->task.owner, s->task.id);
    if (!t && at_task_final(s->state)) {
        send_ref(node, AT_MSG_TASK_FORGET, &s->task, 0); /* as we did */
    } else if (!t) {
        /* Perhaps this master started with an empty journal. Killing what we
         * don't know would then kill everything. */
        at_log("warning: node %s has unknown task %s/%s; leaving it alone", node, s->task.owner, s->task.id);
    } else if (strcmp(t->node->id, node) != 0 || at_task_final(t->state)) {
        send_ref(node, at_task_final(s->state) ? AT_MSG_TASK_FORGET : AT_MSG_TASK_STOP, &s->task, 10000);
    }
}

/**
 * Applies R_ADMIT: lets a peer in, or refuses it.
 *
 * @param r  the record
 */
static void apply_admit(const at_record *r) {
    if (r->len != 9) {
        return;
    }
    uint64_t nonce, granted = 0;
    memcpy(&nonce, r->data + 1, sizeof nonce);
    int result = at_fence_admit(cluster->fence, r->data[0], r->id, r->num, &granted);
    for (link *l = links; l; l = l->next) {
        if (l->nonce != nonce || is_accepted(l)) {
            continue;
        }
        if (result == AT_ERR_FENCED) {
            at_log("refused %s: a newer instance has taken over", r->id);
            at_peer_reject(l->peer, AT_REJECT_FENCED, NULL, "a newer instance has taken over");
        } else if (result != AT_OK) {
            at_peer_reject(l->peer, AT_REJECT_DENIED, NULL, "cannot be admitted");
        } else if (at_peer_accept(l->peer, granted) == AT_OK) {
            at_log("%s %s connected, epoch %llu", l->role == AT_ROLE_AGENT ? "agent" : "scheduler", r->id,
                   (unsigned long long)granted);
        }
        return;
    }
}

/**
 * Applies R_NODE_UP: an agent has connected and reported.
 *
 * @param r  the record
 */
static void apply_node_up(const at_record *r) {
    at_arena       arena = { 0 };
    at_node_report report;
    if (at_decode_node_report(&arena, r->data, r->len, &report) == AT_OK) {
        at_cluster_node_up(cluster, r->id, &report);
        for (uint32_t i = 0; i < report.ntasks; i++) {
            answer_status(r->id, &report.tasks[i]);
        }
        for (size_t i = 0; i < cluster->ntasks; i++) {
            const at_cluster_task *t = cluster->tasks[i];
            if (strcmp(t->node->id, r->id) != 0 || at_task_final(t->state)) {
                continue;
            }
            /* Harmless if the agent already has it. */
            if (t->state != AT_TASK_RUNNING) {
                send_start(t);
            }
            if (t->stop) {
                send_stop(t);
            }
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_STATUS: an agent reported on a task.
 *
 * @param r  the record
 */
static void apply_status(const at_record *r) {
    at_arena       arena = { 0 };
    at_task_status s;
    if (at_decode_task_status(&arena, r->data, r->len, &s) == AT_OK) {
        at_cluster_task_status(cluster, r->id, &s);
        answer_status(r->id, &s);
    }
    at_arena_free(&arena);
}

/**
 * Applies R_CLAIM: decides on it, tells the scheduler, and starts the tasks.
 *
 * @param r  the record
 */
static void apply_claim(const at_record *r) {
    at_arena        arena = { 0 };
    at_buf          b     = { 0 };
    at_claim        claim;
    at_claim_result result;
    if (at_decode_claim(&arena, r->data, r->len, &claim) == AT_OK) {
        at_cluster_claim(cluster, r->id, r->num, &claim, &result);
        if (at_encode_claim_result(&b, &result) == AT_OK) {
            /* Every admin shares an owner; they tell results apart by seq. */
            for (link *l = links; l; l = l->next) {
                int theirs = r->num == 0 ? l->role == AT_ROLE_ADMIN
                                         : l->role == AT_ROLE_SCHEDULER && at_peer_epoch(l->peer) == r->num && strcmp(at_peer_id(l->peer), r->id) == 0;
                if (theirs) {
                    at_peer_send(l->peer, AT_MSG_CLAIM_RESULT, claim.seq, &b);
                }
            }
        }
        for (uint32_t i = 0; result.code == AT_CLAIM_ACCEPTED && i < claim.nplacements; i++) {
            const at_cluster_task *t = at_cluster_find_task(cluster, r->id, claim.placements[i].task.id);
            if (t && t->state == AT_TASK_CLAIMED) {
                send_start(t);
            }
        }
    }
    at_buf_free(&b);
    at_arena_free(&arena);
}

/**
 * Applies R_TASK_STOP: a scheduler wants a task stopped.
 *
 * @param r  the record
 */
static void apply_stop(const at_record *r) {
    at_arena     arena = { 0 };
    at_task_stop m;
    if (at_decode_task_stop(&arena, r->data, r->len, &m) == AT_OK) {
        const at_cluster_task *t = at_cluster_task_stop(cluster, &m);
        if (t) {
            send_stop(t);
        }
    }
    at_arena_free(&arena);
}

/**
 * Applies a part of a snapshot.
 *
 * @param r  the record
 */
static void load_record(const at_record *r) {
    if (!at_cluster_load(cluster, r->type - R_SAVED, r->id, r->num, r->data, r->len)) {
        at_die("the journal holds a snapshot that is not valid");
    }
    at_node *n = at_cluster_node(cluster, r->id);
    if (n) {
        n->down_since = uv_now(at_net_loop(net));
    }
}

/**
 * Saves a part of a snapshot.
 *
 * @param kind  an at_saved_kind
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 * @param ctx   the journal
 */
static void save_record(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx) {
    at_record r = { (uint16_t)(R_SAVED + kind), num, id, data, len };
    at_journal_save(ctx, &r);
}

/**
 * Saves the cluster state, to replace a journal that has become too large.
 *
 * @param j    the journal
 * @param ctx  not used
 */
static void on_save(at_journal *j, void *ctx) {
    (void)ctx;
    at_cluster_save(cluster, save_record, j);
}

/**
 * Applies a record that is on disk. Also runs for old records, at startup.
 *
 * @param r    the record
 * @param ctx  not used
 */
static void on_commit(const at_record *r, void *ctx) {
    (void)ctx;
    at_node *n;
    if (r->type >= R_SAVED) {
        load_record(r);
        return;
    }
    cluster->revision++;
    switch (r->type) {
    case R_ADMIT:
        apply_admit(r);
        break;
    case R_NODE_UP:
        apply_node_up(r);
        break;
    case R_NODE_DOWN:
        at_cluster_node_down(cluster, r->id);
        if ((n = at_cluster_node(cluster, r->id)) != NULL) {
            n->down_since = uv_now(at_net_loop(net));
        }
        break;
    case R_NODE_LOST:
        at_cluster_node_lost(cluster, r->id);
        break;
    case R_TASK_STATUS:
        apply_status(r);
        break;
    case R_CLAIM:
        apply_claim(r);
        break;
    case R_TASK_STOP:
        apply_stop(r);
        break;
    default:
        at_die("unknown journal record %d", r->type);
    }
}

/**
 * Records a change. It takes effect once it is on disk.
 *
 * @param type  the kind of record
 * @param id    its ID
 * @param num   its number
 * @param data  its data
 * @param len   length of the data
 */
static void commit(int type, const char *id, uint64_t num, const void *data, size_t len) {
    at_record r = { (uint16_t)type, num, id, data, len };
    at_journal_append(journal, &r);
}

/* ---- peers ---- */

/**
 * Called when a peer introduces itself.
 *
 * @param p      the peer
 * @param epoch  the epoch it holds, or 0
 * @param ctx    not used
 */
static void on_hello(at_peer *p, uint64_t epoch, void *ctx) {
    (void)ctx;
    link *l  = at_xcalloc(1, sizeof *l);
    l->peer  = p;
    l->role  = at_peer_role(p);
    l->nonce = ++last_nonce;
    l->next  = links;
    links    = l;
    at_peer_set_data(p, l);

    const char *id = at_peer_id(p);
    if (l->role == AT_ROLE_ADMIN) {
        at_peer_accept(p, 1);
    } else if (l->role == AT_ROLE_SCHEDULER && strcmp(id, AT_ADMIN_OWNER) == 0) {
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "this scheduler ID is reserved");
    } else if (epoch && at_fence_current(cluster->fence, l->role, id, epoch)) {
        at_peer_accept(p, epoch); /* a reconnect changes nothing */
    } else {
        uint8_t data[9];
        data[0] = (uint8_t)l->role;
        memcpy(data + 1, &l->nonce, sizeof l->nonce);
        commit(R_ADMIT, id, epoch, data, sizeof data);
    }
}

/**
 * Called when a peer has disconnected.
 *
 * @param p       the peer
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_close(at_peer *p, int reason, void *ctx) {
    (void)ctx;
    link  *l  = at_peer_data(p);
    link **at = &links;
    while (*at != l) {
        at = &(*at)->next;
    }
    *at = l->next;
    /* Unless it already reconnected, or we are the ones shutting down. */
    if (l->reported && !stopping && !find_agent(at_peer_id(p))) {
        at_log("agent %s disconnected (%s)", at_peer_id(p), at_close_reason_name(reason));
        commit(R_NODE_DOWN, at_peer_id(p), 0, NULL, 0);
    }
    free(l);
}

/**
 * Handles a message from an agent. It is decoded here as well as when it is
 * applied, so that only valid messages reach the journal.
 *
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int from_agent(link *l, const at_frame *f, at_arena *arena) {
    const char *id = at_peer_id(l->peer);
    if (f->type == AT_MSG_NODE_REPORT) {
        at_node_report m;
        if (at_decode_node_report(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        l->reported = 1;
        commit(R_NODE_UP, id, 0, f->data, f->len);
        return 1;
    }
    if (f->type == AT_MSG_TASK_STATUS && l->reported) {
        at_task_status m;
        if (at_decode_task_status(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        commit(R_TASK_STATUS, id, 0, f->data, f->len);
        return 1;
    }
    return 0;
}

/**
 * Handles a message from a scheduler or an admin.
 *
 * @param l      the peer's link
 * @param f      the message
 * @param arena  owns what is decoded
 * @return       0 if the message is not acceptable
 */
static int from_scheduler(link *l, const at_frame *f, at_arena *arena) {
    int         admin = l->role == AT_ROLE_ADMIN;
    const char *owner = admin ? AT_ADMIN_OWNER : at_peer_id(l->peer);
    if (f->type == AT_MSG_WATCH) {
        l->watching = 1;
        send_snapshot(l->peer);
        return 1;
    }
    if (f->type == AT_MSG_CLAIM) {
        at_claim m;
        if (f->len > MAX_CLAIM || at_decode_claim(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        commit(R_CLAIM, owner, admin ? 0 : at_peer_epoch(l->peer), f->data, f->len);
        return 1;
    }
    if (f->type == AT_MSG_TASK_STOP) {
        at_task_stop m;
        if (at_decode_task_stop(arena, f->data, f->len, &m) != AT_OK) {
            return 0;
        }
        if (!admin && strcmp(m.task.owner, owner) != 0) {
            return 0;
        }
        commit(R_TASK_STOP, "", 0, f->data, f->len);
        return 1;
    }
    return 0;
}

/**
 * Handles a message from a peer.
 *
 * @param p    the peer
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_peer *p, const at_frame *f, void *ctx) {
    (void)ctx;
    link    *l     = at_peer_data(p);
    at_arena arena = { 0 };
    int      ok    = l->role == AT_ROLE_AGENT ? from_agent(l, f, &arena) : from_scheduler(l, f, &arena);
    if (!ok) {
        at_log("unacceptable message 0x%04x from %s", f->type, at_peer_id(p));
        at_peer_reject(p, AT_REJECT_DENIED, NULL, "unacceptable message");
    }
    at_arena_free(&arena);
}

/* ---- main ---- */

/**
 * Declares nodes lost that have been disconnected for too long.
 *
 * @param timer  the timer
 */
static void on_lost_timer(uv_timer_t *timer) {
    uint64_t now = uv_now(timer->loop);
    for (size_t i = 0; i < cluster->nnodes; i++) {
        at_node *n = cluster->nodes[i];
        if (n->status != AT_NODE_DOWN || now - n->down_since < lost_ms) {
            continue;
        }
        n->down_since = now; /* ask once */
        at_log("node %s is lost", n->id);
        commit(R_NODE_LOST, n->id, 0, NULL, 0);
    }
}

/**
 * Stops the master.
 *
 * @param s    the signal handle
 * @param sig  the signal
 */
static void on_signal(uv_signal_t *s, int sig) {
    (void)s;
    (void)sig;
    stopping = 1;
    at_net_stop(net);
}

/**
 * Explains the options and exits.
 */
static void usage(void) {
    fprintf(stderr,
            "usage: atlas-master [options]\n"
            "  --listen ADDR       default 127.0.0.1:7400\n"
            "  --cluster NAME      default atlas\n"
            "  --journal FILE      default atlas.journal\n"
            "  --lost-after SECS   declare a disconnected node lost; default 60\n");
    exit(2);
}

/**
 * Runs the master.
 *
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int main(int argc, char **argv) {
    const char *addr = "127.0.0.1:7400", *name = "atlas", *path = "atlas.journal";
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc) {
            usage();
        }
        const char *value = argv[i + 1];
        if (strcmp(argv[i], "--listen") == 0) {
            addr = value;
        } else if (strcmp(argv[i], "--cluster") == 0) {
            name = value;
        } else if (strcmp(argv[i], "--journal") == 0) {
            path = value;
        } else if (strcmp(argv[i], "--lost-after") == 0 && atoi(value) > 0) {
            lost_ms = (uint64_t)atoi(value) * 1000;
        } else if (strcmp(argv[i], "--compact") == 0 && at_parse_memory(value)) {
            compact_size = (size_t)at_parse_memory(value);
        } else {
            usage();
        }
    }

    net = at_net_create(NULL);
    if (!net) {
        at_die("cannot create the event loop");
    }
    uv_loop_t        *loop   = at_net_loop(net);
    at_cluster_events events = { on_node_changed, on_task_changed, NULL };
    cluster                  = at_cluster_create(&events);

    static const at_server_handlers handlers = { on_hello, on_message, on_close };
    /* Listening comes first: it keeps a second master off the same journal. No
     * connection is handled until the loop runs. */
    at_server *server = at_server_start(net, addr, name, &handlers, NULL);
    if (!server) {
        at_die("cannot listen on %s as cluster %s", addr, name);
    }
    at_journal_options o = { on_commit, on_save, NULL, compact_size };
    journal              = at_journal_open(loop, path, &o);
    for (size_t i = 0; i < cluster->nnodes; i++) { /* nobody is connected yet */
        if (cluster->nodes[i]->status == AT_NODE_UP) {
            commit(R_NODE_DOWN, cluster->nodes[i]->id, 0, NULL, 0);
        }
    }

    uv_timer_t  lost_timer;
    uv_signal_t sigint, sigterm;
    uv_timer_init(loop, &lost_timer);
    uv_timer_start(&lost_timer, on_lost_timer, 1000, 1000);
    uv_signal_init(loop, &sigint);
    uv_signal_init(loop, &sigterm);
    uv_signal_start(&sigint, on_signal, SIGINT);
    uv_signal_start(&sigterm, on_signal, SIGTERM);

    at_log("cluster %s listening on %s: %zu nodes, %zu tasks", name, addr, cluster->nnodes, cluster->ntasks);
    at_net_run(net);
    at_log("stopping");

    uv_close((uv_handle_t *)&lost_timer, NULL);
    uv_close((uv_handle_t *)&sigint, NULL);
    uv_close((uv_handle_t *)&sigterm, NULL);
    at_journal_close(journal);
    at_net_destroy(net);
    at_server_free(server);
    at_cluster_free(cluster);
    return 0;
}
