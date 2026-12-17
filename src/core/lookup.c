#include "core/lookup.h"

#include "core/util.h"

#include <stdlib.h>
#include <string.h>

/**
 * Copies an ID out of a URL, up to a character that ends it.
 * @param s    where it starts
 * @param end  the characters that end it
 * @param out  set to the ID
 * @return     where it ends, or NULL if it is not a valid ID
 */
static const char *read_id(const char *s, const char *end, char out[AT_ID_MAX + 1]) {
    size_t len = strcspn(s, end);
    if (!len || len > AT_ID_MAX) {
        return NULL;
    }

    memcpy(out, s, len);
    out[len] = '\0';
    return at_id_valid(out) ? s + len : NULL;
}

/**
 * Reads what a lookup asks for: /api/v1/lookup/NAME, or with ?manager=ID.
 * @param url      the URL of the request
 * @param name     set to the name
 * @param manager  set to the manager, or to "" if it is not given
 * @return         nonzero if the URL is valid
 */
int at_lookup_parse(const char *url, char name[AT_ID_MAX + 1], char manager[AT_ID_MAX + 1]) {
    const char *s = strncmp(url, AT_LOOKUP_PATH, strlen(AT_LOOKUP_PATH)) == 0 ? read_id(url + strlen(AT_LOOKUP_PATH), "?", name) : NULL;
    manager[0]    = '\0';
    if (!s) {
        return 0;
    }
    if (!*s) {
        return 1;
    }

    /* The one thing that may follow is the manager. */
    static const char given[] = "?manager=";
    if (strncmp(s, given, strlen(given)) != 0) {
        return 0;
    }
    s = read_id(s + strlen(given), "&", manager);
    return s && !*s;
}

/**
 * Tells whether others can reach a port of a task: one with /local can only
 * be reached from its own machine.
 * @param p  the port
 * @return   nonzero if they can
 */
int at_lookup_port_public(const at_port *p) {
    return !p->local;
}

/**
 * Tells whether a task can be reached: it runs, has not been asked to stop, is
 * healthy if it has a health check, is on a node that is connected and has an
 * address, and has a port that others can reach.
 * @param t  the task
 * @return   nonzero if so
 */
static int reachable(const at_cluster_task *t) {
    int healthy = t->health == AT_HEALTH_UNCHECKED || t->health == AT_HEALTH_GOOD;
    if (t->state != AT_TASK_RUNNING || t->stop || !healthy) {
        return 0;
    }
    if (!t->node || t->node->status != AT_NODE_UP || !*t->node->address) {
        return 0;
    }

    for (uint32_t i = 0; i < t->spec.task.nports; i++) {
        if (at_lookup_port_public(&t->spec.task.ports[i])) {
            return 1;
        }
    }
    return 0;
}

/**
 * Tells whether a task belongs to the group asked for: one that has not
 * ended, of that name, and of that manager if one was given.
 * @param t        the task
 * @param name     the group
 * @param manager  the manager, or ""
 * @return         nonzero if so
 */
static int asked_for(const at_cluster_task *t, const char *name, const char *manager) {
    const char *group = t->spec.task.group;
    if (at_task_final(t->state) || !group || strcmp(group, name) != 0) {
        return 0;
    }
    return !*manager || strcmp(t->spec.owner, manager) == 0;
}

/**
 * Notes a manager whose group it is, once.
 * @param l      the lookup
 * @param owner  the manager
 */
static void add_owner(at_lookup *l, const char *owner) {
    for (size_t i = 0; i < l->nowners && i < AT_LOOKUP_OWNERS; i++) {
        if (strcmp(l->owners[i], owner) == 0) {
            return;
        }
    }
    if (l->nowners < AT_LOOKUP_OWNERS) {
        l->owners[l->nowners] = owner;
    }
    l->nowners++;
}

/**
 * Looks up where a group can be reached. A name is only clear if one manager
 * has a group of that name, of tasks that have not ended; a manager that is
 * given decides it.
 * @param c        the cluster
 * @param name     the group
 * @param manager  its manager, or "" for whichever has one
 * @param out      set to what was found; to be freed
 */
void at_lookup_find(const at_cluster *c, const char *name, const char *manager, at_lookup *out) {
    const at_task_list *group = at_cluster_named(c, name);
    memset(out, 0, sizeof *out);
    if (!group) {
        out->result = AT_LOOKUP_UNKNOWN;
        return;
    }

    for (const at_cluster_task *t = group->first; t; t = t->link[AT_LINK_NAMED].next) {
        if (!asked_for(t, name, manager)) {
            continue;
        }
        add_owner(out, t->spec.owner);
    }

    /* A name is only clear if one manager has it. */
    if (out->nowners != 1) {
        out->result = out->nowners ? AT_LOOKUP_AMBIGUOUS : AT_LOOKUP_UNKNOWN;
        return;
    }

    /* Of that manager's group, the copies that can be reached. */
    out->copies = at_xcalloc(group->n + 1, sizeof *out->copies);
    for (const at_cluster_task *t = group->first; t; t = t->link[AT_LINK_NAMED].next) {
        if (!asked_for(t, name, out->owners[0]) || !reachable(t)) {
            continue;
        }
        out->copies[out->ncopies++] = t;
    }
    out->result = AT_LOOKUP_FOUND;
}

/**
 * Frees what a lookup found.
 * @param l  the lookup
 */
void at_lookup_free(at_lookup *l) {
    free(l->copies);
    memset(l, 0, sizeof *l);
}
