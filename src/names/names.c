#include "names/names.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define SUFFIX       ".atlas"
#define NAME_MAX_LEN (2 * AT_ID_MAX + sizeof SUFFIX + 1)

/* ---- what is in the cluster ---- */

/**
 * Returns the name that a task can be found by.
 * @param t    the task
 * @param out  set to the name
 * @return     0 if it has none: it is not in a group, or there is a dot in
 *             the group or the manager. Two could otherwise have the same one.
 */
static int name_of(const at_task_info *t, char out[NAME_MAX_LEN]) {
    const char *owner = t->status.task.owner;
    if (!*t->group || strchr(t->group, '.') || strchr(owner, '.')) {
        return 0;
    }
    snprintf(out, NAME_MAX_LEN, "%s.%s" SUFFIX, t->group, owner);
    return 1;
}

/**
 * Remembers what the master says about a node.
 * @param names  the names
 * @param f      the message
 * @return       nonzero if it is valid
 */
int at_names_got_node(at_names *names, const at_frame *f) {
    const at_view_node *n = at_view_got_node(&names->view, f);
    return n != NULL;
}

/**
 * Remembers that there is a name.
 * @param names  the names
 * @param name   the name
 */
static void see(at_names *names, const char *name) {
    if (at_names_known(names, name)) {
        return;
    }
    names->seen               = at_xrealloc(names->seen, (names->nseen + 1) * sizeof *names->seen);
    names->seen[names->nseen] = at_xcalloc(1, strlen(name) + 1);
    strcpy(names->seen[names->nseen++], name);
}

/**
 * Remembers what the master says about a task. Of one that has ended, only its
 * name matters.
 * @param names  the names
 * @param f      the message
 * @return       nonzero if it is valid
 */
int at_names_got_task(at_names *names, const at_frame *f) {
    at_view_task *t = at_view_got_task(&names->view, f);
    char          name[NAME_MAX_LEN];
    if (!t) {
        return 0;
    }

    int has_name = name_of(&t->info, name);
    if (has_name) {
        see(names, name);
    }
    if (!has_name || at_task_final(t->info.status.state)) {
        at_view_remove_task(&names->view, t);
    }
    return 1;
}

/**
 * Forgets everything.
 * @param names  the names
 */
void at_names_clear(at_names *names) {
    at_view_clear(&names->view);
    for (size_t i = 0; i < names->nseen; i++) {
        free(names->seen[i]);
    }
    free(names->seen);
    memset(names, 0, sizeof *names);
}

/* ---- finding ---- */

/**
 * Checks whether it is up to us to say whether a name exists.
 * @param name  the name
 * @return      nonzero if so
 */
int at_names_ours(const char *name) {
    size_t n = strlen(name), d = sizeof SUFFIX - 1;
    return strcmp(name, SUFFIX + 1) == 0 || (n >= d && strcmp(name + n - d, SUFFIX) == 0);
}

/**
 * Checks whether a name of ours exists. If so, there may still be no address.
 * @param names  the names
 * @param name   the name
 * @return       nonzero if it does
 */
int at_names_known(const at_names *names, const char *name) {
    for (size_t i = 0; i < names->nseen; i++) {
        if (strcmp(names->seen[i], name) == 0) {
            return 1;
        }
    }

    /* "services.atlas" is not the name of anything, but who says that it does
     * not exist says the same of all names that end in it (RFC 8020). */
    size_t dots = 0;
    for (const char *p = name; *p; p++) {
        dots += *p == '.';
    }
    return dots < 2;
}

/**
 * Checks whether others can use a task.
 * @param t  the task
 * @return   nonzero if so
 */
static int is_usable(const at_task_info *t) {
    if (t->status.state != AT_TASK_RUNNING || t->stopping) {
        return 0;
    }
    if (t->status.health != AT_HEALTH_UNCHECKED && t->status.health != AT_HEALTH_GOOD) {
        return 0;
    }
    for (uint32_t i = 0; i < t->nports; i++) {
        if (!t->ports[i].local) {
            return 1;
        }
    }
    return 0;
}

/**
 * Checks whether an address is in a list.
 * @param list  the list
 * @param n     how many there are in it
 * @param ip    the address
 * @return      nonzero if it is
 */
static int is_in(const at_ipv4 *list, size_t n, const uint8_t ip[4]) {
    for (size_t i = 0; i < n; i++) {
        if (memcmp(list[i].bytes, ip, 4) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Finds the nodes with a task that others can use.
 * @param names   the names
 * @param name    the name of the task
 * @param status  look only at nodes with this at_node_status
 * @param list    set to their addresses; has room for one for every task
 * @return        how many
 */
static size_t collect(const at_names *names, const char *name, int status, at_ipv4 *list) {
    size_t n = 0;
    for (size_t i = 0; i < names->view.ntasks; i++) {
        const at_task_info *t    = &names->view.tasks[i]->info;
        const at_view_node *node = at_view_find_node(&names->view, t->node);
        char                its[NAME_MAX_LEN];
        uint8_t             ip[4];
        if (!node || node->info.status != status || !is_usable(t) || !name_of(t, its) || strcmp(its, name) != 0) {
            continue;
        }

        /* Each node once, and only if it has an IPv4 address. */
        if (uv_inet_pton(AF_INET, node->info.address, ip) == 0 && !is_in(list, n, ip)) {
            memcpy(list[n++].bytes, ip, 4);
        }
    }
    return n;
}

/**
 * Finds where a name is. Nodes that have just lost their connection only count
 * if there are no others: it may be the worker that is being restarted.
 * @param names  the names
 * @param name   the name
 * @param out    set to the addresses, in any order
 * @param max    how many fit
 * @return       how many there are
 */
size_t at_names_find(const at_names *names, const char *name, at_ipv4 *out, size_t max) {
    at_ipv4 *list = at_xcalloc(names->view.ntasks + 1, sizeof *list);
    size_t   n    = collect(names, name, AT_NODE_UP, list);
    if (!n) {
        n = collect(names, name, AT_NODE_DOWN, list);
    }

    size_t found = 0;
    while (n && found < max) {
        size_t i     = (size_t)(at_random64() % n);
        out[found++] = list[i];
        list[i]      = list[--n];
    }
    free(list);
    return found;
}

/**
 * Checks whether a node has a certain address.
 * @param names  the names
 * @param ip     the address
 * @return       nonzero if one does
 */
int at_names_has_node(const at_names *names, const uint8_t ip[4]) {
    for (size_t i = 0; i < names->view.nnodes; i++) {
        uint8_t its[4];
        if (uv_inet_pton(AF_INET, names->view.nodes[i]->info.address, its) == 0 && memcmp(its, ip, 4) == 0) {
            return 1;
        }
    }
    return 0;
}
