#include "core/cluster.h"
#include "core/util.h"

#include <stdint.h>
#include <stdlib.h>

/* Checks the indexes of the cluster against its nodes and tasks, which they
 * follow from: for tests, as it looks at everything. */

/* Where a task is in the cluster's array, to check the order of a list. */
typedef struct {
    const at_cluster_task *t;
    size_t                 place;
} place;

/* What walking the lists of one kind has found. */
typedef struct {
    size_t lists, tasks;
} tally;

/**
 * Compares two places by their task, for sorting.
 * @param a  one
 * @param b  the other
 * @return   their order, as for qsort
 */
static int compare_places(const void *a, const void *b) {
    uintptr_t p = (uintptr_t)((const place *)a)->t, q = (uintptr_t)((const place *)b)->t;
    return (p > q) - (p < q);
}

/**
 * Lists where every task is in the cluster's array, sorted by task.
 * @param c  the cluster
 * @return   the places, to be freed
 */
static place *places_of(const at_cluster *c) {
    place *places = at_xcalloc(c->ntasks + 1, sizeof *places);
    for (size_t i = 0; i < c->ntasks; i++) {
        places[i] = (place){ c->tasks[i], i };
    }
    qsort(places, c->ntasks, sizeof *places, compare_places);
    return places;
}

/**
 * Finds where a task is in the cluster's array.
 * @param c       the cluster
 * @param places  from places_of
 * @param t       the task
 * @return        its place, or SIZE_MAX if the cluster does not have it
 */
static size_t place_of(const at_cluster *c, const place *places, const at_cluster_task *t) {
    place        key   = { t, 0 };
    const place *found = bsearch(&key, places, c->ntasks, sizeof *places, compare_places);
    return found ? found->place : SIZE_MAX;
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
 * Tells which list of a kind a task says that it is in.
 * @param c     the cluster
 * @param t     the task
 * @param link  the kind, an at_task_link
 * @return      the list, or NULL if it is in none of that kind
 */
static const at_task_list *home(const at_cluster *c, const at_cluster_task *t, int link) {
    const at_task_list *in[AT_LINKS] = {
        [AT_LINK_NODE]            = &t->node->tasks,
        [AT_LINK_OWNER]           = t->owner ? &t->owner->tasks : NULL,
        [AT_LINK_NAMED]           = t->named,
        [AT_LINK_FORGETTABLE]     = t->forgettable,
        [AT_LINK_FORGETTABLE_ALL] = t->forgettable ? &c->forgettable_all : NULL,
    };
    return in[link];
}

/**
 * Checks that a task is found by its ID, that it names the lists that its
 * owner and group lead to, and that it is filed as what it is.
 * @param c  the cluster
 * @param t  the task
 * @return   what is wrong, or NULL
 */
static const char *verify_task(const at_cluster *c, const at_cluster_task *t) {
    if (at_cluster_find_task(c, t->spec.owner, t->spec.task.id) != t) {
        return "a task is not found by its ID";
    }
    if (!t->owner || t->owner != at_map_get(c->owners, t->spec.owner, "") || !t->named || t->named != at_cluster_named(c, group_of(t))) {
        return "a task is not in the list of its owner or its group";
    }

    /* What it is follows from its state, its end, and whether it is unseen. */
    int forgettable = t->ended && !t->unseen;
    int unseen      = t->unseen && at_task_final(t->state);
    if ((t->forgettable != NULL) != forgettable || t->filed_unseen != unseen) {
        return "a task is filed as what it is not";
    }
    if (forgettable && t->forgettable != at_map_get(c->forgettable, t->spec.owner, group_of(t))) {
        return "a task is not in the list of its group's tasks that may be forgotten";
    }
    return NULL;
}

/**
 * Checks every task, and counts those that may be forgotten.
 * @param c            the cluster
 * @param forgettable  set to how many may be
 * @return             what is wrong, or NULL
 */
static const char *verify_tasks(const at_cluster *c, size_t *forgettable) {
    *forgettable = 0;
    if (at_map_count(c->task_ids) != c->ntasks) {
        return "the index of tasks by ID has more or fewer than there are";
    }

    for (size_t i = 0; i < c->ntasks; i++) {
        const char *e = verify_task(c, c->tasks[i]);
        if (e) {
            return e;
        }
        *forgettable += c->tasks[i]->forgettable != NULL;
    }
    return NULL;
}

/**
 * Checks that every node is found by its ID, and counts those with tasks.
 * @param c         the cluster
 * @param nonempty  set to how many have tasks
 * @return          what is wrong, or NULL
 */
static const char *verify_nodes(const at_cluster *c, size_t *nonempty) {
    *nonempty = 0;
    if (at_map_count(c->node_ids) != c->nnodes) {
        return "the index of nodes has more or fewer than there are";
    }

    for (size_t i = 0; i < c->nnodes; i++) {
        const at_node *n = c->nodes[i];
        if (at_cluster_node(c, n->id) != n) {
            return "a node is not found by its ID";
        }

        /* A list that its count says is empty has no ends either. */
        if (!n->tasks.n && (n->tasks.first || n->tasks.last)) {
            return "a node without tasks has a list of them";
        }
        *nonempty += n->tasks.n != 0;
    }
    return NULL;
}

/**
 * Walks a list from its first task. Each task links back to the one before,
 * says that it is in this list, and is one of the cluster's; in a list that
 * keeps the order of the cluster's array, it comes after the one before.
 * @param c       the cluster
 * @param l       the list
 * @param link    its kind, an at_task_link
 * @param places  from places_of
 * @param out     counts the list and its tasks
 * @return        what is wrong, or NULL
 */
static const char *verify_list(const at_cluster *c, const at_task_list *l, int link, const place *places, tally *out) {
    const at_cluster_task *prev = NULL;
    size_t                 n = 0, last = 0;

    for (const at_cluster_task *t = l->first; t; prev = t, t = t->link[link].next) {
        size_t at = place_of(c, places, t);
        if (at == SIZE_MAX || t->link[link].prev != prev || home(c, t, link) != l) {
            return "a list has a task that it should not have";
        }

        /* The lists of tasks that may be forgotten have no order. */
        if (link < AT_LINK_FORGETTABLE && n && at <= last) {
            return "a list is not in the order of the cluster's tasks";
        }
        last = at;
        n++;
    }

    if (n != l->n || l->last != prev) {
        return "a list has another count or end than its tasks";
    }
    out->lists++;
    out->tasks += n;
    return NULL;
}

/**
 * Walks every list of one kind. Each is reached from its first task.
 * @param c       the cluster
 * @param link    the kind, an at_task_link
 * @param places  from places_of
 * @param out     counts the lists and their tasks
 * @return        what is wrong, or NULL
 */
static const char *verify_kind(const at_cluster *c, int link, const place *places, tally *out) {
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_cluster_task *t = c->tasks[i];
        const at_task_list    *l = home(c, t, link);
        if (!l || t->link[link].prev) {
            continue;
        }

        if (l->first != t) {
            return "a task is first in a list that does not start with it";
        }
        const char *e = verify_list(c, l, link, places, out);
        if (e) {
            return e;
        }
    }
    return NULL;
}

/**
 * Checks that every manager counts the tasks that it has not seen end.
 * @param c  the cluster
 * @return   what is wrong, or NULL
 */
static const char *verify_unseen(const at_cluster *c) {
    for (size_t i = 0; i < c->ntasks; i++) {
        const at_owner *o = c->tasks[i]->owner;
        if (o->tasks.first != c->tasks[i]) {
            continue;
        }

        size_t unseen = 0;
        for (const at_cluster_task *t = o->tasks.first; t; t = t->link[AT_LINK_OWNER].next) {
            unseen += t->filed_unseen != 0;
        }
        if (unseen != o->unseen) {
            return "a manager counts more or fewer tasks that it has not seen end";
        }
    }
    return NULL;
}

/**
 * Walks the lists of every kind, and checks that they have every task once,
 * and that there are as many as their maps have.
 * @param c            the cluster
 * @param nonempty     how many nodes have tasks
 * @param forgettable  how many tasks may be forgotten
 * @return             what is wrong, or NULL
 */
static const char *verify_lists(const at_cluster *c, size_t nonempty, size_t forgettable) {
    const size_t lists[AT_LINKS] = { nonempty, at_map_count(c->owners), at_map_count(c->named), at_map_count(c->forgettable), forgettable != 0 };
    const size_t tasks[AT_LINKS] = { c->ntasks, c->ntasks, c->ntasks, forgettable, forgettable };
    place       *places          = places_of(c);
    const char  *e               = NULL;

    for (int link = 0; !e && link < AT_LINKS; link++) {
        tally found = { 0, 0 };
        e           = verify_kind(c, link, places, &found);
        if (!e && (found.lists != lists[link] || found.tasks != tasks[link])) {
            e = "an index has more or fewer lists or tasks than there are";
        }
    }

    free(places);
    return e;
}

/**
 * Checks that the indexes of a cluster agree with its nodes and tasks.
 * @param c  the cluster
 * @return   what is wrong, or NULL if nothing is
 */
const char *at_cluster_verify(const at_cluster *c) {
    size_t      nonempty = 0, forgettable = 0;
    const char *e = verify_nodes(c, &nonempty);
    if (!e) {
        e = verify_tasks(c, &forgettable);
    }

    /* When no task may be forgotten, no list of them is walked. */
    if (!e && !forgettable && (c->forgettable_all.first || c->forgettable_all.n)) {
        e = "the list of all tasks that may be forgotten has some, and none may be";
    }
    if (!e) {
        e = verify_lists(c, nonempty, forgettable);
    }
    return e ? e : verify_unseen(c);
}
