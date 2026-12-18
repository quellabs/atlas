#include "core/cluster.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Creates an empty cluster.
 * @param events  what to call when something changes
 * @return        the cluster
 */
at_cluster *at_cluster_create(const at_cluster_events *events) {
    at_cluster *c = at_xcalloc(1, sizeof *c);
    c->fence      = at_fence_create();
    c->events     = *events;

    /* The indexes. */
    c->node_ids    = at_map_create();
    c->task_ids    = at_map_create();
    c->owners      = at_map_create();
    c->named       = at_map_create();
    c->forgettable = at_map_create();
    if (!c->fence || !c->node_ids || !c->task_ids || !c->owners || !c->named || !c->forgettable) {
        at_die("out of memory");
    }
    return c;
}

/**
 * Exits if we cannot read what the masters have saved. Nothing may have been
 * written by then.
 * @param version  the version of it
 */
void at_cluster_check_version(uint64_t version) {
    if (version > AT_STATE_VERSION) {
        at_die("a newer Atlas has saved the cluster's state, and this one cannot read it");
    }
    if (version < AT_STATE_OLDEST) {
        at_die("an older Atlas has saved the cluster's state, and this one cannot read it any more");
    }
}

/**
 * Sets the version of what the masters save. Exits if we do not know it.
 * @param c        the cluster
 * @param version  the version
 */
void at_cluster_set_version(at_cluster *c, uint64_t version) {
    at_cluster_check_version(version);
    c->version = (int)version;
}

/**
 * Frees a task.
 * @param t  the task
 */
static void task_free(at_cluster_task *t) {
    at_arena_free(&t->arena);
    free(t);
}

/**
 * Frees a node.
 * @param n  the node
 */
static void node_free(at_node *n) {
    at_cluster_set_volumes(n, NULL, 0);
    at_cluster_set_attributes(n, NULL, 0);
    free(n->volumes);
    free(n->attributes);
    free(n);
}

/**
 * Frees a cluster.
 * @param c  the cluster
 */
void at_cluster_free(at_cluster *c) {
    if (!c) {
        return;
    }

    /* What each node, task and document owns. */
    for (size_t i = 0; i < c->nnodes; i++) {
        node_free(c->nodes[i]);
    }
    for (size_t i = 0; i < c->ntasks; i++) {
        task_free(c->tasks[i]);
    }
    for (size_t i = 0; i < c->ndocuments; i++) {
        free(c->documents[i].data);
    }

    at_cluster_clear_blocks(c);
    free(c->documents);

    at_arena_free(&c->chain_arena);
    at_buf_free(&c->chain_data);
    at_buf_free(&c->history);
    free(c->nodes);
    free(c->tasks);
    at_fence_free(c->fence);

    /* The indexes, and the lists that they own. */
    at_map_free(c->node_ids, NULL);
    at_map_free(c->task_ids, NULL);
    at_map_free(c->owners, free);
    at_map_free(c->named, free);
    at_map_free(c->forgettable, free);
    free(c);
}

/**
 * Finds a node.
 * @param c   the cluster
 * @param id  its ID
 * @return    the node, or NULL
 */
at_node *at_cluster_node(const at_cluster *c, const char *id) {
    return at_map_get(c->node_ids, id, "");
}

/**
 * Finds a task.
 * @param c      the cluster
 * @param owner  the manager that owns the task
 * @param id     its ID
 * @return       the task, or NULL
 */
at_cluster_task *at_cluster_find_task(const at_cluster *c, const char *owner, const char *id) {
    return at_map_get(c->task_ids, owner, id);
}

/**
 * Finds the tasks of a group, whoever owns them.
 * @param c      the cluster
 * @param group  the group
 * @return       the tasks, in the order of the cluster's; or NULL if there are none
 */
const at_task_list *at_cluster_named(const at_cluster *c, const char *group) {
    return at_map_get(c->named, group, "");
}

/**
 * Tells whoever is listening that a node has changed.
 * @param c  the cluster
 * @param n  the node
 */
static void node_changed(at_cluster *c, const at_node *n) {
    if (c->events.node_changed) {
        c->events.node_changed(n, c->events.ctx);
    }
}

/**
 * Tells whoever is listening that a task has changed.
 * @param c  the cluster
 * @param t  the task
 */
static void task_changed(at_cluster *c, const at_cluster_task *t) {
    if (c->events.task_changed) {
        c->events.task_changed(t, c->events.ctx);
    }
}

/* ---- indexes ---- */

/**
 * Lets a key of a map lead to a value, or exits.
 * @param m      the map
 * @param a      the key's first string
 * @param b      its second
 * @param value  the value
 */
static void put(at_map *m, const char *a, const char *b, void *value) {
    if (!at_map_put(m, a, b, value)) {
        at_die("out of memory");
    }
}

/**
 * Tells the group of a task.
 * @param t  the task
 * @return   its group, or "" if it has none
 */
static const char *group_of(const at_cluster_task *t) {
    return t->spec.task.group ? t->spec.task.group : "";
}

/**
 * Adds a task at the end of a list.
 * @param l     the list
 * @param t     the task
 * @param link  which of its links the list uses, an at_task_link
 */
static void list_append(at_task_list *l, at_cluster_task *t, int link) {
    t->link[link].prev = l->last;
    t->link[link].next = NULL;
    if (l->last) {
        l->last->link[link].next = t;
    } else {
        l->first = t;
    }
    l->last = t;
    l->n++;
}

/**
 * Takes a task out of a list. The others keep their order.
 * @param l     the list
 * @param t     the task, which is in it
 * @param link  which of its links the list uses, an at_task_link
 */
static void list_unlink(at_task_list *l, at_cluster_task *t, int link) {
    at_cluster_task *prev = t->link[link].prev, *next = t->link[link].next;
    if (prev) {
        prev->link[link].next = next;
    } else {
        l->first = next;
    }

    if (next) {
        next->link[link].prev = prev;
    } else {
        l->last = prev;
    }

    t->link[link].prev = t->link[link].next = NULL;
    l->n--;
}

/**
 * Finds the list that a key of a map leads to, or makes it.
 * @param m  the map, of at_task_list
 * @param a  the key's first string
 * @param b  its second
 * @return   the list
 */
static at_task_list *list_in(at_map *m, const char *a, const char *b) {
    at_task_list *l = at_map_get(m, a, b);
    if (!l) {
        l = at_xcalloc(1, sizeof *l);
        put(m, a, b, l);
    }
    return l;
}

/**
 * Takes a task out of a list that a map has, and the list out of the map once
 * it is empty.
 * @param m     the map, of at_task_list
 * @param a     the list's key, its first string
 * @param b     its second
 * @param l     the list
 * @param t     the task
 * @param link  which of its links the list uses, an at_task_link
 */
static void leave_list(at_map *m, const char *a, const char *b, at_task_list *l, at_cluster_task *t, int link) {
    list_unlink(l, t, link);
    if (!l->n) {
        at_map_remove(m, a, b);
        free(l);
    }
}

/**
 * Files a task that has just been added: by its ID, its node, its owner and
 * its group. Each list gets it at the end, as the cluster's array does.
 * @param c  the cluster
 * @param t  the task
 */
static void file_task(at_cluster *c, at_cluster_task *t) {
    put(c->task_ids, t->spec.owner, t->spec.task.id, t);
    list_append(&t->node->tasks, t, AT_LINK_NODE);
    t->named = list_in(c->named, group_of(t), "");
    list_append(t->named, t, AT_LINK_NAMED);

    /* The first task of a manager makes its entry. */
    t->owner = at_map_get(c->owners, t->spec.owner, "");
    if (!t->owner) {
        t->owner = at_xcalloc(1, sizeof *t->owner);
        put(c->owners, t->spec.owner, "", t->owner);
    }
    list_append(&t->owner->tasks, t, AT_LINK_OWNER);
}

/**
 * Puts a task in the lists of those that may be forgotten, or takes it out.
 * @param c            the cluster
 * @param t            the task
 * @param forgettable  whether it is to be in them
 */
static void file_forgettable(at_cluster *c, at_cluster_task *t, int forgettable) {
    if (forgettable == (t->forgettable != NULL)) {
        return;
    }

    if (forgettable) {
        t->forgettable = list_in(c->forgettable, t->spec.owner, group_of(t));
        list_append(t->forgettable, t, AT_LINK_FORGETTABLE);
        list_append(&c->forgettable_all, t, AT_LINK_FORGETTABLE_ALL);
        return;
    }
    leave_list(c->forgettable, t->spec.owner, group_of(t), t->forgettable, t, AT_LINK_FORGETTABLE);
    list_unlink(&c->forgettable_all, t, AT_LINK_FORGETTABLE_ALL);
    t->forgettable = NULL;
}

/**
 * Files a task as what it is: one that may be forgotten, or that has ended
 * without its owner having seen it; or neither. Every change to its state,
 * its end or whether it is unseen is followed by this.
 * @param c  the cluster
 * @param t  the task
 */
static void classify(at_cluster *c, at_cluster_task *t) {
    file_forgettable(c, t, t->ended && !t->unseen);

    /* Its owner counts it while it has ended unseen. */
    int unseen = t->unseen && at_task_final(t->state);
    if (unseen && !t->filed_unseen) {
        t->owner->unseen++;
    }
    if (!unseen && t->filed_unseen) {
        t->owner->unseen--;
    }
    t->filed_unseen = unseen;
}

/**
 * Takes a task out of every index, before it is forgotten.
 * @param c  the cluster
 * @param t  the task
 */
static void unfile_task(at_cluster *c, at_cluster_task *t) {
    file_forgettable(c, t, 0);
    if (t->filed_unseen) {
        t->owner->unseen--;
    }
    t->filed_unseen = 0;

    at_map_remove(c->task_ids, t->spec.owner, t->spec.task.id);
    list_unlink(&t->node->tasks, t, AT_LINK_NODE);
    leave_list(c->named, group_of(t), "", t->named, t, AT_LINK_NAMED);

    /* A manager without tasks leaves the index. */
    list_unlink(&t->owner->tasks, t, AT_LINK_OWNER);
    if (!t->owner->tasks.n) {
        at_map_remove(c->owners, t->spec.owner, "");
        free(t->owner);
    }
    t->owner = NULL;
}

/* ---- tasks ---- */

/**
 * Returns a task's resources to its node.
 * @param t  the task
 */
static void release(at_cluster_task *t) {
    t->node->used_cpu -= t->spec.task.resources.cpu_milli;
    t->node->used_memory -= t->spec.task.resources.memory;
}

/**
 * Adds a claimed task, and takes its resources from its node.
 * @param c      the cluster
 * @param n      the node
 * @param start  the task, which is copied
 * @return       the task
 */
static at_cluster_task *add_task(at_cluster *c, at_node *n, const at_task_start *start) {
    /* Encoding and decoding it makes a copy that lives in the task's arena. */
    at_cluster_task *t = at_xcalloc(1, sizeof *t);
    at_buf           b = { 0 };
    if (at_encode_task_start(&b, start) != AT_OK || at_decode_task_start(&t->arena, b.data, b.len, &t->spec) != AT_OK) {
        at_die("cannot copy a claimed task");
    }
    at_buf_free(&b);

    t->node  = n;
    t->state = AT_TASK_CLAIMED;
    n->used_cpu += t->spec.task.resources.cpu_milli;
    n->used_memory += t->spec.task.resources.memory;

    if (c->ntasks == c->tasks_cap) {
        c->tasks_cap = c->tasks_cap ? c->tasks_cap * 2 : 64;
        c->tasks     = at_xrealloc(c->tasks, c->tasks_cap * sizeof *c->tasks);
    }
    c->tasks[c->ntasks++] = t;
    file_task(c, t);
    return t;
}

/**
 * Loads a task as it was saved, onto a node that has been loaded already.
 * @param c  the cluster
 * @param m  the task
 * @return   nonzero if it is valid
 */
int at_cluster_load_task(at_cluster *c, const at_saved_task *m) {
    at_node *n = at_cluster_node(c, m->node);
    if (!n || at_cluster_find_task(c, m->start.owner, m->start.task.id)) {
        return 0;
    }

    at_cluster_task *t = add_task(c, n, &m->start);
    t->exit_code       = m->exit_code;
    t->epoch           = m->epoch;
    t->seq             = m->seq;
    t->ended           = m->ended;
    t->stop            = m->stop;
    t->health          = m->health;
    t->unseen          = m->unseen;

    /* Whether it was taken over in a recovery, and with whose proof. */
    t->by_made    = m->by_made;
    t->taken_over = m->taken_over;
    snprintf(t->by, sizeof t->by, "%s", m->by);

    /* A task that has ended gives its resources back. */
    t->state = m->state;
    snprintf(t->message, sizeof t->message, "%s", m->message);
    if (at_task_final(t->state)) {
        release(t);
    }
    classify(c, t);
    return 1;
}

/**
 * Moves a task to another state, and frees its resources if it has ended.
 * Does nothing if it cannot move there. The node is told of first: whoever
 * hears of the end of a task then already knows what that has freed.
 * @param c          the cluster
 * @param t          the task
 * @param state      the new state
 * @param exit_code  the container's exit code
 * @param message    the reason, or ""
 */
static void set_state(at_cluster *c, at_cluster_task *t, uint8_t state, int32_t exit_code, const char *message) {
    if (at_task_transition(t->state, state) != AT_TRANSITION_CHANGED) {
        return;
    }

    t->state     = state;
    t->exit_code = exit_code;
    snprintf(t->message, sizeof t->message, "%s", message);
    classify(c, t);
    if (at_task_final(state)) {
        release(t);
        node_changed(c, t->node);
    }
    task_changed(c, t);
}

/**
 * Finds the task that ended first, in a list of those that may be forgotten.
 * Their order in the list does not count: each end has its own number.
 * @param l     the list
 * @param link  which link of the tasks the list uses, an at_task_link
 * @return      the task, or NULL if the list is empty
 */
static at_cluster_task *first_ended(const at_task_list *l, int link) {
    at_cluster_task *first = NULL;
    for (at_cluster_task *t = l->first; t; t = t->link[link].next) {
        if (first && t->ended >= first->ended) {
            continue;
        }
        first = t;
    }
    return first;
}

/**
 * Forgets a task.
 * @param c  the cluster
 * @param t  the task
 */
static void forget(at_cluster *c, at_cluster_task *t) {
    unfile_task(c, t);
    size_t i = 0;
    while (c->tasks[i] != t) {
        i++;
    }
    c->ntasks--;
    memmove(c->tasks + i, c->tasks + i + 1, (c->ntasks - i) * sizeof *c->tasks);
    task_free(t);
}

/**
 * Forgets a task if there are too many that have ended. The order of the tasks
 * stays the same.
 * @param c  the cluster
 * @param t  the task that has been added to those; it may be the one that goes
 */
static void forget_one(at_cluster *c, const at_cluster_task *t) {
    /* A group is a group of one owner. */
    const at_task_list *group = at_map_get(c->forgettable, t->spec.owner, group_of(t));
    if (group && group->n > AT_KEEP_PER_GROUP) {
        forget(c, first_ended(group, AT_LINK_FORGETTABLE));
    }
    if (c->forgettable_all.n > AT_KEEP_ENDED) {
        forget(c, first_ended(&c->forgettable_all, AT_LINK_FORGETTABLE_ALL));
    }
}

/**
 * Notes that a node has confirmed that a task has ended.
 * @param c  the cluster
 * @param t  the task, which may be gone afterwards
 */
static void confirm_end(at_cluster *c, at_cluster_task *t) {
    if (t->ended) {
        return;
    }
    t->ended = ++c->ended;
    classify(c, t);
    if (!t->unseen) {
        forget_one(c, t);
    }
}

/**
 * Notes that the owner of a task knows how it has ended, unless another
 * instance has taken over from the one that says so.
 * @param c      the cluster
 * @param epoch  the epoch of the owner
 * @param ref    which task
 */
void at_cluster_task_seen(at_cluster *c, uint64_t epoch, const at_task_ref *ref) {
    at_cluster_task *t = at_cluster_find_task(c, ref->owner, ref->id);
    if (!t || !t->unseen || !at_task_final(t->state) || !at_fence_current(c->fence, AT_ROLE_MANAGER, ref->owner, epoch)) {
        return;
    }
    t->unseen = 0;
    classify(c, t);
    if (t->ended) {
        forget_one(c, t);
    }
}

/**
 * Applies what a node says about a task. Ignored unless the task is on that
 * node and may move to that state.
 * @param c     the cluster
 * @param node  the node's ID
 * @param s     the status
 */
void at_cluster_task_status(at_cluster *c, const char *node, const at_task_status *s) {
    at_cluster_task *t = at_cluster_find_task(c, s->task.owner, s->task.id);
    if (!t || strcmp(t->node->id, node) != 0) {
        return;
    }

    /* The health of a task that has ended no longer changes. A new health is
     * told here only if the state is the same; otherwise set_state tells. */
    int other = t->health != s->health && !at_task_final(t->state);
    int later = t->state != s->state; /* then set_state tells */
    if (other) {
        t->health = s->health;
    }
    set_state(c, t, s->state, s->exit_code, s->message);
    if (other && !later) {
        task_changed(c, t);
    }

    if (at_task_final(s->state)) {
        confirm_end(c, t);
    }
}

/**
 * Notes that a task is to be stopped, unless it is a manager that asks for
 * it and another one has taken over from that.
 * @param c      the cluster
 * @param epoch  the epoch of the owner, or 0 if it is not fenced
 * @param ref    which task
 * @return       the task, or NULL if there is nothing to stop
 */
at_cluster_task *at_cluster_task_stop(at_cluster *c, uint64_t epoch, const at_task_ref *ref) {
    if (epoch && !at_fence_current(c->fence, AT_ROLE_MANAGER, ref->owner, epoch)) {
        return NULL;
    }

    at_cluster_task *t = at_cluster_find_task(c, ref->owner, ref->id);
    if (!t || at_task_final(t->state)) {
        return NULL;
    }
    if (!t->stop) {
        t->stop = 1;
        task_changed(c, t);
    }
    return t;
}

/* ---- nodes ---- */

/**
 * Adds a node.
 * @param c     the cluster
 * @param id    the node's ID
 * @param os    its operating system
 * @param arch  its architecture
 * @return      the node
 */
at_node *at_cluster_add_node(at_cluster *c, const char *id, const char *os, const char *arch) {
    at_node *n = at_xcalloc(1, sizeof *n);
    snprintf(n->id, sizeof n->id, "%s", id);
    snprintf(n->os, sizeof n->os, "%s", os);
    snprintf(n->arch, sizeof n->arch, "%s", arch);

    c->nodes              = at_xrealloc(c->nodes, (c->nnodes + 1) * sizeof *c->nodes);
    c->nodes[c->nnodes++] = n;
    put(c->node_ids, n->id, "", n);
    return n;
}

/**
 * Replaces a list of texts that a node owns by copies of others.
 * @param list   the node's list
 * @param count  its length
 * @param texts  the new texts
 * @param n      how many
 */
static void set_texts(const char ***list, uint32_t *count, const char *const *texts, uint32_t n) {
    for (uint32_t i = 0; i < *count; i++) {
        free((char *)(uintptr_t)(*list)[i]);
    }
    *list  = at_xrealloc(*list, (n + 1) * sizeof **list);
    *count = n;
    for (uint32_t i = 0; i < n; i++) {
        size_t size = strlen(texts[i]) + 1;
        (*list)[i]  = memcpy(at_xcalloc(1, size), texts[i], size);
    }
}

/**
 * Sets which volumes a node has.
 * @param n         the node
 * @param volumes   their names, which are copied
 * @param nvolumes  how many
 */
void at_cluster_set_volumes(at_node *n, const char *const *volumes, uint32_t nvolumes) {
    set_texts(&n->volumes, &n->nvolumes, volumes, nvolumes);
}

/**
 * Sets the attributes of a node.
 * @param n            the node
 * @param attributes   "name=value", which are copied
 * @param nattributes  how many
 */
void at_cluster_set_attributes(at_node *n, const char *const *attributes, uint32_t nattributes) {
    set_texts(&n->attributes, &n->nattributes, attributes, nattributes);
}

/**
 * Replaces the chain of the instance by a longer one.
 * @param c      the cluster
 * @param chain  an encoded at_chain, which is copied
 * @param len    its length
 * @return       nonzero if it is valid, and longer
 */
int at_cluster_set_chain(at_cluster *c, const uint8_t *chain, size_t len) {
    at_buf   data  = { 0 };
    at_arena arena = { 0 };
    at_chain m;
    at_buf_add(&data, chain, len);
    if (at_decode_chain(&arena, data.data, data.len, &m) != AT_OK || m.n <= c->chain.n) {
        at_arena_free(&arena);
        at_buf_free(&data);
        return 0;
    }

    at_arena_free(&c->chain_arena);
    at_buf_free(&c->chain_data);
    c->chain       = m;
    c->chain_arena = arena;
    c->chain_data  = data;
    return 1;
}

/**
 * Makes this a new instance of the cluster, which follows the one it was: see
 * docs/recovery.md. Every node has to join it, and claims are refused until
 * the recovery is done. A chain that is not longer than ours changes nothing.
 * @param c      the cluster
 * @param chain  the new instance's chain, an encoded at_chain
 * @param len    its length
 * @return       nonzero if it is valid
 */
int at_cluster_recover(at_cluster *c, const uint8_t *chain, size_t len) {
    if (!at_cluster_set_chain(c, chain, len)) {
        return 0;
    }
    c->recovering = 1;

    /* No node has joined the new instance yet. */
    for (size_t i = 0; i < c->nnodes; i++) {
        at_node *n       = c->nodes[i];
        n->joined        = 0;
        n->trusted_by[0] = 0;
        if (n->status == AT_NODE_UP) {
            n->status = AT_NODE_DOWN;
            node_changed(c, n);
        }
    }
    return 1;
}

/**
 * Adds a task that a node already has, before the node has joined an instance
 * that was recovered: see docs/recovery.md. Only then, and only once: a node
 * that has joined has no tasks that we did not give it. Whether the task may
 * be taken over, the leader checked before it recorded this. A cluster that
 * was never recovered takes over nothing.
 * @param c   the cluster
 * @param id  the node's ID
 * @param m   the task, which is copied, and whose proof it had
 */
void at_cluster_adopt(at_cluster *c, const char *id, const at_adopt *m) {
    at_node *n = at_cluster_node(c, id);
    if (!c->chain.n || (n && n->joined) || at_cluster_find_task(c, m->start.owner, m->start.task.id)) {
        return;
    }

    if (!n) {
        n         = at_cluster_add_node(c, id, "unknown", "unknown");
        n->status = AT_NODE_DOWN;
    }

    at_cluster_task *t = add_task(c, n, &m->start);
    t->state           = AT_TASK_RUNNING; /* never to be started: we do not know all of it */
    t->unseen          = strcmp(m->start.owner, AT_ADMIN_OWNER) != 0;
    t->by_made         = m->by_made;
    t->taken_over      = 1;
    snprintf(t->by, sizeof t->by, "%s", m->by);
    classify(c, t);

    task_changed(c, t);
    node_changed(c, n);
}

/**
 * Checks whether a task was taken over with the proof of a master that has
 * been blocked since: an admin should look at it. See docs/recovery.md.
 * @param c  the cluster
 * @param t  the task
 * @return   nonzero if it was
 */
int at_cluster_doubtful(const at_cluster *c, const at_cluster_task *t) {
    return t->by[0] && at_cluster_is_blocked(c, t->by, t->by_made);
}

/**
 * Takes what a node's report says of the node itself, and adds the node if it
 * is new.
 * @param c   the cluster
 * @param id  its ID
 * @param r   its report
 * @return    the node
 */
static at_node *describe_node(at_cluster *c, const char *id, const at_node_report *r) {
    at_node *n = at_cluster_node(c, id);
    if (!n) {
        n = at_cluster_add_node(c, id, r->os, r->arch);
    }

    snprintf(n->os, sizeof n->os, "%s", r->os);
    snprintf(n->arch, sizeof n->arch, "%s", r->arch);
    at_cluster_set_volumes(n, r->volumes, r->nvolumes);
    at_cluster_set_attributes(n, r->attributes, r->nattributes);
    snprintf(n->address, sizeof n->address, "%s", r->address ? r->address : "");
    n->total = r->total;
    return n;
}

/**
 * Notes that a node's worker cannot show where its containers come from,
 * after a recovery: it waits for an admin. Its tasks are left as they are,
 * so that managers do not start them again.
 * @param c   the cluster
 * @param id  its ID
 * @param r   its report
 */
void at_cluster_node_unverified(at_cluster *c, const char *id, const at_node_report *r) {
    const at_node *known = at_cluster_node(c, id);
    if (known && known->joined) {
        return;
    }
    at_node *n = describe_node(c, id, r);
    n->status  = AT_NODE_UNVERIFIED;
    node_changed(c, n);
}

/**
 * Notes that an admin trusts an unverified node: its containers are taken
 * over without proof, until it joins.
 * @param c   the cluster
 * @param id  its ID
 * @param by  the admin
 */
void at_cluster_trust(const at_cluster *c, const char *id, const char *by) {
    at_node *n = at_cluster_node(c, id);
    if (n && n->status == AT_NODE_UNVERIFIED) {
        snprintf(n->trusted_by, sizeof n->trusted_by, "%s", by);
    }
}

/**
 * Compares two references to tasks, for sorting.
 * @param a  one, an at_task_ref *
 * @param b  the other
 * @return   their order, as for qsort
 */
static int compare_refs(const void *a, const void *b) {
    const at_task_ref *p = *(const at_task_ref *const *)a, *q = *(const at_task_ref *const *)b;
    int                o = strcmp(p->owner, q->owner);
    return o ? o : strcmp(p->id, q->id);
}

/**
 * Lists the tasks of a node that were running and that its report does not
 * mention: they are gone. One that was not running yet may simply not have
 * reached the node: it is sent again. One whose end is confirmed already has
 * nothing left to change.
 * @param n     the node
 * @param r     its report
 * @param gone  set to the tasks, in the order of the node's; to be freed
 * @return      how many
 */
static size_t find_gone(const at_node *n, const at_node_report *r, at_cluster_task ***gone) {
    /* The tasks of the report, in order, to search. */
    const at_task_ref **refs = at_xcalloc(r->ntasks + 1, sizeof *refs);
    for (uint32_t i = 0; i < r->ntasks; i++) {
        refs[i] = &r->tasks[i].task;
    }
    qsort(refs, r->ntasks, sizeof *refs, compare_refs);

    size_t k = 0;
    *gone    = at_xcalloc(n->tasks.n + 1, sizeof **gone);
    for (at_cluster_task *t = n->tasks.first; t; t = t->link[AT_LINK_NODE].next) {
        at_task_ref        ref = { t->spec.owner, t->spec.task.id };
        const at_task_ref *key = &ref;
        if (t->state < AT_TASK_RUNNING || t->ended || bsearch(&key, refs, r->ntasks, sizeof *refs, compare_refs)) {
            continue;
        }
        (*gone)[k++] = t;
    }

    free(refs);
    return k;
}

/**
 * Notes that a node has connected. Adds it if it is new, and catches up on
 * its tasks.
 * @param c   the cluster
 * @param id  its ID
 * @param r   its report
 */
void at_cluster_node_up(at_cluster *c, const char *id, const at_node_report *r) {
    at_node *n       = describe_node(c, id, r);
    n->status        = AT_NODE_UP;
    n->joined        = 1;
    n->trusted_by[0] = 0;
    node_changed(c, n);

    for (uint32_t i = 0; i < r->ntasks; i++) {
        at_cluster_task_status(c, id, &r->tasks[i]);
    }

    /* A running task the node does not mention is gone. They are found first,
     * as confirming an end may forget a task; and the last is done first. */
    at_cluster_task **gone;
    size_t            k = find_gone(n, r, &gone);
    while (k-- > 0) {
        set_state(c, gone[k], AT_TASK_LOST, -1, "the container disappeared");
        confirm_end(c, gone[k]);
    }
    free(gone);
}

/**
 * Notes that a node has disconnected.
 * @param c   the cluster
 * @param id  its ID
 */
void at_cluster_node_down(at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (!n || n->status != AT_NODE_UP) {
        return;
    }
    n->status = AT_NODE_DOWN;
    node_changed(c, n);
}

/**
 * Makes the tasks of a node lost, and tells that the node has changed. Tasks
 * that have ended stay as they are: set_state does not move them.
 * @param c    the cluster
 * @param n    the node
 * @param why  the message of each task
 */
static void lose_tasks(at_cluster *c, const at_node *n, const char *why) {
    for (at_cluster_task *t = n->tasks.first; t; t = t->link[AT_LINK_NODE].next) {
        set_state(c, t, AT_TASK_LOST, -1, why);
    }
    node_changed(c, n);
}

/**
 * Gives up on a node, if it is still disconnected. Its tasks are lost.
 * @param c   the cluster
 * @param id  its ID
 */
void at_cluster_node_lost(at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (!n || n->status != AT_NODE_DOWN) {
        return;
    }
    n->status = AT_NODE_LOST;
    lose_tasks(c, n, "the node was lost");
}

/**
 * Forgets a node that a person says is gone, while it is not connected. Its
 * tasks that had not ended are lost. Who owns them does not change, and they
 * are kept: if the node comes back, it is told to stop them, so that nothing
 * runs twice. See docs/setup.md.
 * @param c   the cluster
 * @param id  its ID
 * @return    nonzero if it was removed
 */
int at_cluster_remove_node(at_cluster *c, const char *id) {
    at_node *n = at_cluster_node(c, id);
    if (!n || (n->status != AT_NODE_DOWN && n->status != AT_NODE_LOST && n->status != AT_NODE_UNVERIFIED)) {
        return 0;
    }

    n->status        = AT_NODE_REMOVED;
    n->trusted_by[0] = 0;
    lose_tasks(c, n, "the node was removed");
    return 1;
}

/* ---- documents ---- */

/**
 * Finds a document.
 * @param c     the cluster
 * @param name  its name
 * @return      the document, or NULL
 */
const at_stored_document *at_cluster_document(const at_cluster *c, const char *name) {
    for (size_t i = 0; i < c->ndocuments; i++) {
        if (strcmp(c->documents[i].name, name) == 0) {
            return &c->documents[i];
        }
    }
    return NULL;
}

/**
 * Stores a document, in place of any with the same name.
 * @param c     the cluster
 * @param name  its name
 * @param data  what is in it, which is copied
 * @param len   its length
 */
void at_cluster_set_document(at_cluster *c, const char *name, const uint8_t *data, size_t len) {
    const at_stored_document *old = at_cluster_document(c, name);
    size_t                    i   = old ? (size_t)(old - c->documents) : c->ndocuments++;
    if (!old) {
        c->documents    = at_xrealloc(c->documents, c->ndocuments * sizeof *c->documents);
        c->documents[i] = (at_stored_document){ 0 };
        snprintf(c->documents[i].name, sizeof c->documents[i].name, "%s", name);
    }

    at_stored_document *d = &c->documents[i];
    free(d->data);
    d->data = at_xcalloc(1, len + 1);
    d->len  = len;
    if (len) {
        memcpy(d->data, data, len);
    }
}

/* ---- blocked certificates ---- */

/**
 * Finds what was last done about the certificates for an ID.
 * @param c   the cluster
 * @param id  the ID
 * @return    the block, which may have been undone, or NULL
 */
const at_stored_block *at_cluster_find_block(const at_cluster *c, const char *id) {
    for (size_t i = c->nblocks; i-- > 0;) {
        if (strcmp(c->blocks[i].id, id) == 0) {
            return &c->blocks[i];
        }
    }
    return NULL;
}

/**
 * Counts the IDs for which something was done.
 * @param c  the cluster
 * @return   how many
 */
size_t at_cluster_count_blocks(const at_cluster *c) {
    size_t n = 0;
    for (size_t i = 0; i < c->nblocks; i++) {
        n += at_cluster_find_block(c, c->blocks[i].id) == &c->blocks[i];
    }
    return n;
}

/**
 * Forgets the certificates that no block names any more.
 * @param c  the cluster
 */
static void forget_certs(at_cluster *c) {
    size_t kept = 0;
    for (size_t i = 0; i < c->ncerts; i++) {
        int used = 0;
        for (size_t k = 0; k < c->nblocks; k++) {
            used = used || c->blocks[k].cert == i;
        }
        if (!used) {
            at_buf_free(&c->certs[i]);
            continue;
        }

        /* Those after it move up. */
        for (size_t k = 0; k < c->nblocks; k++) {
            c->blocks[k].cert = c->blocks[k].cert == i ? kept : c->blocks[k].cert;
        }
        c->certs[kept++] = c->certs[i];
    }
    c->ncerts = kept;
}

/**
 * Forgets the oldest block that has been followed by another for the same ID.
 * @param c  the cluster
 */
static void forget_block(at_cluster *c) {
    for (size_t i = 0; i < c->nblocks; i++) {
        if (at_cluster_find_block(c, c->blocks[i].id) != &c->blocks[i]) {
            at_buf_free(&c->blocks[i].record);
            c->nblocks--;
            memmove(c->blocks + i, c->blocks + i + 1, (c->nblocks - i) * sizeof *c->blocks);
            forget_certs(c);
            return;
        }
    }
}

/**
 * Finds a certificate that is kept, or keeps it.
 * @param c     the cluster
 * @param cert  the certificate
 * @return      its place
 */
static size_t keep_cert(at_cluster *c, const at_cert *cert) {
    for (size_t i = 0; i < c->ncerts; i++) {
        if (c->certs[i].len == cert->len && memcmp(c->certs[i].data, cert->data, cert->len) == 0) {
            return i;
        }
    }
    c->certs            = at_xrealloc(c->certs, (c->ncerts + 1) * sizeof *c->certs);
    c->certs[c->ncerts] = (at_buf){ 0 };
    at_buf_add(&c->certs[c->ncerts], cert->data, cert->len);
    return c->ncerts++;
}

/**
 * Blocks the certificates for an ID, or undoes that. The time up to which they
 * are blocked never goes back. The caller has checked the block.
 * @param c     the cluster
 * @param info  what it does, and who did it
 * @param b     the block as the admin signed it
 * @param cert  the admin's certificate
 */
void at_cluster_block(at_cluster *c, const at_block_info *info, const at_block *b, const at_cert *cert) {
    const at_stored_block *last = at_cluster_find_block(c, info->id);
    at_stored_block        s    = { .blocked = info->blocked, .until = info->until, .by_made = info->by_made, .at = info->at };
    snprintf(s.id, sizeof s.id, "%s", info->id);
    snprintf(s.by, sizeof s.by, "%s", info->by);
    if (last && last->until > s.until) {
        s.until = last->until;
    }
    if (at_encode_block(&s.record, b) != AT_OK) {
        at_die("cannot keep the block of %s", info->id);
    }

    s.cert                  = keep_cert(c, cert);
    c->blocks               = at_xrealloc(c->blocks, (c->nblocks + 1) * sizeof *c->blocks);
    c->blocks[c->nblocks++] = s;
    if (c->nblocks > AT_MAX_BLOCKS) {
        forget_block(c);
    }
}

/**
 * Forgets all blocks, as a recovery starts from a history of its own.
 * @param c  the cluster
 */
void at_cluster_clear_blocks(at_cluster *c) {
    for (size_t i = 0; i < c->nblocks; i++) {
        at_buf_free(&c->blocks[i].record);
    }
    for (size_t i = 0; i < c->ncerts; i++) {
        at_buf_free(&c->certs[i]);
    }

    free(c->blocks);
    free(c->certs);
    c->blocks  = NULL;
    c->certs   = NULL;
    c->nblocks = c->ncerts = 0;
}

/**
 * Makes the blocks that workers keep: for each ID the last, with the
 * certificates of who signed them.
 * @param c      the cluster
 * @param arena  owns what is decoded
 * @param out    set to the blocks; free its lists with free()
 */
void at_cluster_block_set(const at_cluster *c, at_arena *arena, at_block_set *out) {
    memset(out, 0, sizeof *out);
    out->blocks = at_xcalloc(c->nblocks + 1, sizeof *out->blocks);
    out->certs  = at_xcalloc(c->ncerts + 1, sizeof *out->certs);
    for (size_t i = 0; i < c->ncerts; i++) {
        out->certs[i] = (at_cert){ c->certs[i].data, (uint32_t)c->certs[i].len };
    }
    out->ncerts = (uint32_t)c->ncerts;

    for (size_t i = 0; i < c->nblocks; i++) {
        const at_stored_block *s = &c->blocks[i];
        if (at_cluster_find_block(c, s->id) == s && at_decode_block(arena, s->record.data, s->record.len, &out->blocks[out->nblocks]) == AT_OK) {
            out->nblocks++;
        }
    }
}

/**
 * Checks whether a certificate has been blocked.
 * @param c     the cluster
 * @param id    the ID that it is for
 * @param made  when it was made
 * @return      nonzero if it has
 */
int at_cluster_is_blocked(const at_cluster *c, const char *id, uint64_t made) {
    const at_stored_block *b = at_cluster_find_block(c, id);
    return b && b->blocked && made <= b->until;
}

/**
 * Returns a block in the form of a message.
 * @param b  the block, which owns the text
 * @return   the message
 */
at_block_info at_cluster_show_block(const at_stored_block *b) {
    return (at_block_info){ b->id, b->blocked != 0, b->until, b->by, b->by_made, b->at };
}

/* ---- managers ---- */

/**
 * Tells what a manager has in the cluster.
 * @param c     the cluster
 * @param id    its ID
 * @param info  set to what it has; whether it is connected is not known here
 * @return      nonzero if it has anything: a task that runs, one whose end it
 *              has not seen, or a document
 */
int at_cluster_manager(const at_cluster *c, const char *id, at_manager_info *info) {
    int             some = at_cluster_document(c, id) != NULL;
    const at_owner *o    = at_map_get(c->owners, id, "");
    *info                = (at_manager_info){ .id = id };

    for (const at_cluster_task *t = o ? o->tasks.first : NULL; t; t = t->link[AT_LINK_OWNER].next) {
        /* A task that has ended counts only while its end is unseen, and uses
         * nothing any more. */
        some |= t->unseen;
        if (at_task_final(t->state)) {
            continue;
        }
        some = 1;
        info->ntasks++;
        info->used.cpu_milli += t->spec.task.resources.cpu_milli;
        info->used.memory += t->spec.task.resources.memory;
    }

    return some;
}

/**
 * Removes the texts of a manager.
 * @param c   the cluster
 * @param id  its ID
 */
static void remove_documents(at_cluster *c, const char *id) {
    size_t n = 0;
    for (size_t i = 0; i < c->ndocuments; i++) {
        if (strcmp(c->documents[i].name, id) == 0) {
            free(c->documents[i].data);
        } else {
            c->documents[n++] = c->documents[i];
        }
    }
    c->ndocuments = n;
}

/**
 * Removes a manager: its tasks are to be stopped, and its texts and what it
 * has not seen yet are forgotten. An instance that still runs somewhere cannot
 * change anything any more.
 * @param c   the cluster
 * @param id  its ID
 * @return    how many tasks are to be stopped
 */
size_t at_cluster_remove_manager(at_cluster *c, const char *id) {
    uint64_t epoch;
    size_t   n = 0;
    at_fence_admit(c->fence, AT_ROLE_MANAGER, id, 0, &epoch);
    at_fence_set_removed(c->fence, AT_ROLE_MANAGER, id, 1);
    remove_documents(c, id);

    /* From the end, as some go; and only the one in hand does. */
    const at_owner  *o    = at_map_get(c->owners, id, "");
    at_cluster_task *prev = NULL;
    for (at_cluster_task *t = o ? o->tasks.last : NULL; t; t = prev) {
        prev = t->link[AT_LINK_OWNER].prev;

        /* A task whose end its node has confirmed is forgotten; one that has
         * not ended is to be stopped. */
        t->unseen = 0;
        classify(c, t);
        if (t->ended) {
            forget(c, t);
        } else if (!at_task_final(t->state)) {
            at_task_ref ref = { t->spec.owner, t->spec.task.id };
            at_cluster_task_stop(c, 0, &ref);
            n++;
        }
    }

    return n;
}

/* ---- claims ---- */

/**
 * Checks whether a node has room for a task.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it fits
 */
static int fits(const at_node *n, const at_task *t) {
    uint64_t cpu = n->total.cpu_milli, memory = n->total.memory;
    if (n->used_cpu > cpu || t->resources.cpu_milli > cpu - n->used_cpu) {
        return 0;
    }
    return n->used_memory <= memory && t->resources.memory <= memory - n->used_memory;
}

/**
 * Compares two ports, for sorting.
 * @param a  one
 * @param b  the other
 * @return   their order, as for qsort
 */
static int compare_ports(const void *a, const void *b) {
    const at_taken_port *p = a, *q = b;
    return p->port != q->port ? (p->port > q->port) - (p->port < q->port) : p->protocol - q->protocol;
}

/**
 * Lists the ports of a node that tasks have.
 * @param n    the node
 * @param out  set to the ports, in order; to be freed
 * @return     how many
 */
size_t at_cluster_taken_ports(const at_node *n, at_taken_port **out) {
    size_t count = 0;
    *out         = NULL;
    for (const at_cluster_task *t = n->tasks.first; t; t = t->link[AT_LINK_NODE].next) {
        if (at_task_final(t->state)) {
            continue;
        }

        for (uint32_t k = 0; k < t->spec.task.nports; k++) {
            const at_port *p = &t->spec.task.ports[k];
            *out             = at_xrealloc(*out, (count + 1) * sizeof **out);
            (*out)[count++]  = (at_taken_port){ p->host, p->protocol };
        }
    }

    if (count) {
        qsort(*out, count, sizeof **out, compare_ports);
    }
    return count;
}

/**
 * Checks whether a node has the ports free that a task needs.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it has
 */
static int has_ports(const at_node *n, const at_task *t) {
    for (uint32_t i = 0; i < t->nports; i++) {
        /* The task may not ask for the same port twice. */
        const at_port *p = &t->ports[i];
        for (uint32_t k = 0; k < i; k++) {
            if (t->ports[k].host == p->host && t->ports[k].protocol == p->protocol) {
                return 0;
            }
        }

        /* No task on the node that has not ended may have it. */
        for (const at_cluster_task *o = n->tasks.first; o; o = o->link[AT_LINK_NODE].next) {
            if (at_task_final(o->state)) {
                continue;
            }
            for (uint32_t q = 0; q < o->spec.task.nports; q++) {
                if (o->spec.task.ports[q].host == p->host && o->spec.task.ports[q].protocol == p->protocol) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

/**
 * Checks whether a node has the volumes that a task needs.
 * @param n  the node
 * @param t  the task
 * @return   nonzero if it has
 */
static int has_volumes(const at_node *n, const at_task *t) {
    for (uint32_t i = 0; i < t->nmounts; i++) {
        uint32_t k = 0;
        while (k < n->nvolumes && strcmp(n->volumes[k], t->mounts[i].volume) != 0) {
            k++;
        }
        if (k == n->nvolumes) {
            return 0;
        }
    }
    return 1;
}

/**
 * Adds one task of a claim to the cluster.
 * @param c      the cluster
 * @param owner  the manager that owns the task
 * @param epoch  the owner's epoch, or 0 if it is not fenced
 * @param seq    the claim's number
 * @param keep   whether to keep its end until the owner has seen it
 * @param p      the task, and where it goes
 * @return       an at_claim_code
 */
static int place(at_cluster *c, const char *owner, uint64_t epoch, uint64_t seq, int keep, const at_placement *p) {
    at_node *n = at_cluster_node(c, p->node);
    if (!n || n->status != AT_NODE_UP) {
        return AT_CLAIM_UNKNOWN_NODE;
    }
    if (at_cluster_find_task(c, owner, p->task.id)) {
        return AT_CLAIM_DUPLICATE;
    }

    /* The node must have what the task needs; the first thing it lacks is the
     * answer. */
    if (!has_volumes(n, &p->task)) {
        return AT_CLAIM_NO_VOLUME;
    }
    if (!fits(n, &p->task)) {
        return AT_CLAIM_NO_FIT;
    }
    if (!has_ports(n, &p->task)) {
        return AT_CLAIM_PORT_TAKEN;
    }

    at_task_start    start = { owner, p->task };
    at_cluster_task *t     = add_task(c, n, &start);
    t->epoch               = epoch;
    t->seq                 = seq;
    t->unseen              = keep;
    classify(c, t);
    return AT_CLAIM_ACCEPTED;
}

/**
 * Checks a condition of a claim.
 * @param c      the cluster
 * @param owner  the manager that owns the task
 * @param k      the condition
 * @return       nonzero if it holds
 */
static int holds(const at_cluster *c, const char *owner, const at_condition *k) {
    const at_node *n = at_cluster_node(c, k->node);
    for (const at_cluster_task *t = n ? n->tasks.first : NULL; t; t = t->link[AT_LINK_NODE].next) {
        if (!at_task_final(t->state) && strcmp(t->spec.owner, owner) == 0 && strcmp(t->spec.task.group, k->group) == 0) {
            return 0;
        }
    }
    return 1;
}

/**
 * Checks whether a claim is a repeat of one that was accepted.
 * @param c      the cluster
 * @param owner  the manager that owns the task
 * @param epoch  the owner's epoch, or 0 if it is not fenced
 * @param claim  the claim
 * @return       nonzero if it is
 */
static int already_accepted(const at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim) {
    for (uint32_t i = 0; i < claim->nplacements; i++) {
        const at_cluster_task *t = at_cluster_find_task(c, owner, claim->placements[i].task.id);
        if (!t || t->epoch != epoch || t->seq != claim->seq) {
            return 0;
        }
    }
    return 1;
}

/**
 * Checks whether a manager leaves too many tasks that have ended for us to
 * keep.
 * @param c      the cluster
 * @param owner  the manager
 * @return       nonzero if it does
 */
static int leaves_too_many(const at_cluster *c, const char *owner) {
    const at_owner *o = at_map_get(c->owners, owner, "");
    return o && o->unseen >= AT_KEEP_UNSEEN;
}

/**
 * Decides on a claim that is not a repeat, and adds its tasks one by one, up
 * to the first that does not fit.
 * @param c       the cluster
 * @param owner   the manager that owns the task
 * @param epoch   the owner's epoch, or 0 if it is not fenced
 * @param claim   the claim
 * @param keep    whether to keep the ends of its tasks until the owner has seen them
 * @param result  its index is set to the condition or placement that failed
 * @return        an at_claim_code
 */
static int decide(at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim, int keep, at_claim_result *result) {
    if (keep && leaves_too_many(c, owner)) {
        return AT_CLAIM_UNSEEN;
    }

    for (uint32_t i = 0; i < claim->nconditions; i++) {
        result->index = i;
        if (!holds(c, owner, &claim->conditions[i])) {
            return AT_CLAIM_CONDITION;
        }
    }

    for (uint32_t i = 0; i < claim->nplacements; i++) {
        result->index = i;
        int code      = place(c, owner, epoch, claim->seq, keep, &claim->placements[i]);
        if (code != AT_CLAIM_ACCEPTED) {
            return code;
        }
    }
    return AT_CLAIM_ACCEPTED;
}

/**
 * Takes back the tasks that a refused claim added, the last first.
 * @param c      the cluster
 * @param first  how many tasks there were before the claim
 */
static void undo_claim(at_cluster *c, size_t first) {
    while (c->ntasks > first) {
        at_cluster_task *t = c->tasks[--c->ntasks];
        unfile_task(c, t);
        release(t);
        task_free(t);
    }
}

/**
 * Decides on a claim, all or nothing. Repeating an accepted claim is accepted
 * again, without effect.
 * @param c       the cluster
 * @param owner   the manager that owns the task
 * @param epoch   the owner's epoch, or 0 if it is not fenced
 * @param claim   the claim
 * @param keep    whether to keep the ends of its tasks until the owner has seen them
 * @param result  set to the answer
 */
void at_cluster_claim(at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim, int keep,
                      at_claim_result *result) {
    static const char *const messages[AT_CLAIM_CODES] = {
        "",
        "not enough resources",
        "no such node, or it is not connected",
        "the task ID is in use",
        "a condition did not hold",
        "over quota",
        "a newer instance has taken over",
        "the node does not have a volume that the task needs",
        "a port is taken",
        "too many of its owner's tasks have ended without the owner having seen it",
        "the cluster is being recovered; claim again once that is done",
    };
    memset(result, 0, sizeof *result);
    result->seq      = claim->seq;
    result->revision = c->revision;

    /* An instance that has been replaced, or a cluster that is being recovered,
     * claims nothing. A repeat of an accepted claim is accepted again as it is. */
    int    code  = AT_CLAIM_ACCEPTED;
    size_t first = c->ntasks;
    if (epoch && !at_fence_current(c->fence, AT_ROLE_MANAGER, owner, epoch)) {
        code = AT_CLAIM_FENCED;
    } else if (c->recovering) {
        code = AT_CLAIM_RECOVERING;
    } else if (!already_accepted(c, owner, epoch, claim)) {
        code = decide(c, owner, epoch, claim, keep, result);
    }

    /* Only an accepted claim leaves its tasks, and only then is anyone told. */
    if (code != AT_CLAIM_ACCEPTED) {
        undo_claim(c, first);
    } else {
        result->index = 0;
        for (size_t i = first; i < c->ntasks; i++) {
            task_changed(c, c->tasks[i]);
            node_changed(c, c->tasks[i]->node);
        }
    }

    result->code    = (uint8_t)code;
    result->message = messages[code];
}
