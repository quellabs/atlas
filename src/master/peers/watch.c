#include "master/peers/watch.h"

#include "master/master.h"
#include "master/peers/managers.h"

#include <stdlib.h>

/**
 * Encodes a node for watchers.
 * @param b  the buffer
 * @param n  the node
 * @return   nonzero on success
 */
static int encode_node(at_buf *b, const at_node *n) {
    const at_cluster *c = at_master_cluster();
    at_taken_port    *ports;
    size_t            count = at_cluster_taken_ports(n, &ports);
    at_node_info      m     = { 0 };

    /* What it is, and what it has used of what it has. */
    m.revision = c->revision;
    m.id       = n->id;
    m.status   = n->status;
    m.os       = n->os;
    m.arch     = n->arch;
    m.total    = n->total;
    m.used     = (at_resources){ (uint32_t)n->used_cpu, n->used_memory };

    /* What it offers, and the ports that its tasks have taken. */
    m.volumes     = n->volumes;
    m.nvolumes    = n->nvolumes;
    m.address     = n->address;
    m.attributes  = n->attributes;
    m.nattributes = n->nattributes;
    m.ports       = ports;
    m.nports      = (uint32_t)(count < AT_MAX_TAKEN ? count : AT_MAX_TAKEN);

    int ok = at_encode_node_info(b, &m) == AT_OK;
    free(ports);
    return ok;
}

/**
 * Encodes a task for watchers.
 * @param b  the buffer
 * @param t  the task
 * @return   nonzero on success
 */
static int encode_task(at_buf *b, const at_cluster_task *t) {
    const at_cluster *c = at_master_cluster();
    at_task_info      m = {
        c->revision,
        { { t->spec.owner, t->spec.task.id }, t->state, t->exit_code, t->message, t->health },
        t->spec.task.group,
        t->node->id,
        t->spec.task.image,
        t->spec.task.resources,
        t->stop != 0,
        t->spec.task.ports,
        t->spec.task.nports,
        (uint8_t)at_cluster_doubtful(c, t),
        (uint8_t)t->taken_over
    };
    return at_encode_task_info(b, &m) == AT_OK;
}

/**
 * Encodes whether the cluster is being recovered, for watchers.
 * @param b  the buffer
 * @return   nonzero if there is something to tell: the cluster was recovered
 */
static int encode_recovery(at_buf *b) {
    const at_cluster *c = at_master_cluster();
    at_recovery_state m = { c->chain.n, (uint8_t)(c->recovering != 0) };
    return c->chain.n && at_encode_recovery_state(b, &m) == AT_OK;
}

/**
 * Encodes whether a manager is connected to us, the leader, away, or removed
 * by an admin, for watchers. A removed one that connects again is let in, and
 * so is no longer removed.
 * @param b   the buffer
 * @param id  the manager's ID
 * @return    nonzero on success
 */
static int encode_manager(at_buf *b, const char *id) {
    at_manager_status m = { id, AT_MANAGER_AWAY };
    if (at_peers_find(AT_ROLE_MANAGER, id)) {
        m.status = AT_MANAGER_CONNECTED;
    } else if (at_fence_removed(at_master_cluster()->fence, AT_ROLE_MANAGER, id)) {
        m.status = AT_MANAGER_REMOVED;
    }
    return at_encode_manager_status(b, &m) == AT_OK;
}

/**
 * Sends a message to everyone who is watching.
 * @param type  the message type
 * @param b     the message
 */
static void tell_watchers(uint16_t type, const at_buf *b) {
    for (const at_link *l = at_peers_first(); l; l = l->next) {
        if (!l->watching) {
            continue;
        }
        at_link_send(l, type, 0, b);
    }
}

/**
 * Tells watchers whether the cluster is being recovered.
 */
void at_watch_recovery(void) {
    at_buf b = { 0 };
    if (encode_recovery(&b)) {
        tell_watchers(AT_MSG_RECOVERY, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers what is known of a manager, after it has connected,
 * disconnected or been removed. Another instance of it may still be
 * connected, or already.
 * @param id  the manager's ID
 */
void at_watch_manager(const char *id) {
    at_buf b = { 0 };
    if (encode_manager(&b, id)) {
        tell_watchers(AT_MSG_MANAGER_STATUS, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers about a node that has changed.
 * @param n    the node
 * @param ctx  not used
 */
void at_watch_node_changed(const at_node *n, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_node(&b, n)) {
        tell_watchers(AT_MSG_NODE, &b);
    }
    at_buf_free(&b);
}

/**
 * Tells watchers about a task that has changed.
 * @param t    the task
 * @param ctx  not used
 */
void at_watch_task_changed(const at_cluster_task *t, void *ctx) {
    (void)ctx;
    at_buf b = { 0 };
    if (encode_task(&b, t)) {
        tell_watchers(AT_MSG_TASK, &b);
    }
    at_buf_free(&b);
}

/* Where every node, task and manager goes: to a watcher, or into a view. */
typedef struct {
    void  (*put)(uint16_t type, const at_buf *b, void *ctx);
    void *ctx;
} sink;

/**
 * Hands on what is known of a manager.
 * @param id   the manager's ID
 * @param ctx  the sink
 */
static void put_manager(const char *id, void *ctx) {
    at_buf b = { 0 };
    if (encode_manager(&b, id)) {
        const sink *s = ctx;
        s->put(AT_MSG_MANAGER_STATUS, &b, s->ctx);
    }
    at_buf_free(&b);
}

/**
 * Hands on every node, every task and every manager.
 * @param s  the sink
 */
static void put_everything(const sink *s) {
    const at_cluster *c = at_master_cluster();
    at_buf            b = { 0 };
    for (size_t i = 0; i < c->nnodes; i++) {
        if (!encode_node(&b, c->nodes[i])) {
            continue;
        }
        s->put(AT_MSG_NODE, &b, s->ctx);
    }

    for (size_t i = 0; i < c->ntasks; i++) {
        if (!encode_task(&b, c->tasks[i])) {
            continue;
        }
        s->put(AT_MSG_TASK, &b, s->ctx);
    }
    at_buf_free(&b);
    at_managers_each(put_manager, (void *)(uintptr_t)s);
}

/**
 * Sends a watcher a message.
 * @param type  the message type
 * @param b     the message
 * @param ctx   the watcher's link
 */
static void to_link(uint16_t type, const at_buf *b, void *ctx) {
    at_link_send(ctx, type, 0, b);
}

/**
 * Puts a message into a view, as a watcher that receives it would.
 * @param type  the message type
 * @param b     the message
 * @param ctx   the view
 */
static void to_view(uint16_t type, const at_buf *b, void *ctx) {
    at_frame f = { type, 0, 0, b->data, b->len };
    if (type == AT_MSG_NODE) {
        at_view_got_node(ctx, &f);
    } else if (type == AT_MSG_TASK) {
        at_view_got_task(ctx, &f);
    } else {
        at_view_got_manager(ctx, &f);
    }
}

/**
 * Fills a view with every node, task and manager, as a watcher sees them
 * after WATCH: for the admins' web page (docs/web.md).
 * @param v  the view, empty
 */
void at_watch_view(at_view *v) {
    sink s = { to_view, v };
    put_everything(&s);
}

/**
 * Sends a new watcher everything there is: every node, every task, every
 * manager, whether the cluster is being recovered, and then SYNCED.
 * @param l  its link
 */
static void send_snapshot(const at_link *l) {
    const at_cluster *c = at_master_cluster();
    at_buf            b = { 0 };
    sink              s = { to_link, (void *)(uintptr_t)l };
    put_everything(&s);

    if (encode_recovery(&b)) {
        at_link_send(l, AT_MSG_RECOVERY, 0, &b);
    }
    at_synced m = { c->revision };
    if (at_encode_synced(&b, &m) == AT_OK) {
        at_link_send(l, AT_MSG_SYNCED, 0, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a peer a document.
 * @param l           its link
 * @param type        the message type
 * @param request_id  the request ID
 * @param name        the document's name
 * @param d           the document; NULL is sent as an empty one
 */
void at_watch_send_document(const at_link *l, uint16_t type, uint64_t request_id, const char *name, const at_stored_document *d) {
    at_document m = { name, d ? d->data : NULL, d ? (uint32_t)d->len : 0 };
    at_buf      b = { 0 };
    if (at_encode_document(&b, &m) == AT_OK) {
        at_link_send(l, type, request_id, &b);
    }
    at_buf_free(&b);
}

/**
 * Sends a manager its document, if there is one.
 * @param l  the manager's link
 */
static void send_own_document(const at_link *l) {
    const at_stored_document *d = at_cluster_document(at_master_cluster(), at_link_id(l));
    if (d) {
        at_watch_send_document(l, AT_MSG_DOCUMENT, 0, d->name, d);
    }
}

/**
 * Starts telling a manager or an admin of every change. A manager gets its
 * document first.
 * @param l  its link
 */
void at_watch_start(at_link *l) {
    l->watching = 1;
    if (l->role != AT_ROLE_ADMIN) {
        send_own_document(l);
    }
    send_snapshot(l);
}

/**
 * Finds a manager that wants to know of changes.
 * @param id  its ID
 * @return    its link, or NULL
 */
static const at_link *find_watcher(const char *id) {
    const at_link *l = at_peers_find(AT_ROLE_MANAGER, id);
    return l && l->watching ? l : NULL;
}

/**
 * Gives a manager its document again, after it has changed, if it watches.
 * @param name  the manager's ID, the document's name
 */
void at_watch_document_changed(const char *name) {
    const at_link *owner = find_watcher(name);
    if (owner) {
        send_own_document(owner);
    }
}
