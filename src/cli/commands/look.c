#include "cli/commands/look.h"

#include "atlas/state.h"
#include "core/json.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

static int show_all; /* also the tasks that have ended */

/**
 * Prints which ports of a node are taken, as a column.
 * @param n  the node
 */
static void print_ports(const at_node_info *n) {
    int width = 0;
    for (uint32_t i = 0; i < n->nports; i++) {
        char name[AT_PORT_NAME];
        at_view_port_name(&n->ports[i], name);
        width += printf("%s%s", i ? "," : "", name);
    }
    printf("%*s", width < 18 ? 18 - width : 0, "");
}

/**
 * Prints the attributes of a node on a line of their own, if it has any.
 * @param n  the node
 */
static void print_attributes(const at_node_info *n) {
    if (!n->nattributes) {
        return;
    }
    printf("%-20s", "");
    for (uint32_t k = 0; k < n->nattributes; k++) {
        printf(" %s", n->attributes[k]);
    }
    printf("\n");
}

/**
 * Prints the nodes.
 */
static void print_nodes(void) {
    const at_view *view = at_admin_view();
    printf("%-20s %-6s %-14s %15s %21s  %-18s %s\n", "NODE", "STATUS", "PLATFORM", "CPU USED", "MEMORY USED (MiB)", "PORTS USED", "VOLUMES");

    for (size_t i = 0; i < view->nnodes; i++) {
        const at_node_info *n = &view->nodes[i]->info;
        char                platform[2 * AT_ID_MAX + 2], cpu[32], memory[48];
        if (n->status == AT_NODE_REMOVED) {
            continue;
        }

        /* CPU in cores and memory in MiB, each as used / total. */
        snprintf(platform, sizeof platform, "%s/%s", n->os, n->arch);
        snprintf(cpu, sizeof cpu, "%.2f / %.2f", n->used.cpu_milli / 1000.0, n->total.cpu_milli / 1000.0);
        snprintf(memory, sizeof memory, "%llu / %llu", (unsigned long long)(n->used.memory >> 20),
                 (unsigned long long)(n->total.memory >> 20));

        printf("%-20s %-6s %-14s %15s %21s  ", n->id, at_node_status_word(n->status), platform, cpu, memory);
        print_ports(n);
        for (uint32_t k = 0; k < n->nvolumes; k++) {
            printf(" %s", n->volumes[k]);
        }
        printf("\n");
        print_attributes(n);
    }
    at_admin_finish(0);
}

/**
 * Names the health of a task.
 * @param health  an at_health
 * @return        the name, or "" if it has no health check
 */
static const char *health_name(int health) {
    static const char *const names[] = { "", "health not known yet", "healthy", "unhealthy" };
    return health <= AT_HEALTH_BAD ? names[health] : "";
}

/**
 * Says what there is to say about a task besides its state: a warning, or
 * what fits the state.
 * @param t       the task
 * @param detail  set to the text
 * @param size    room in detail
 */
static void describe(const at_task_info *t, char *detail, size_t size) {
    if (t->doubtful) {
        snprintf(detail, size, "warning: the master that signed it was blocked after the recovery; look at it");
        return;
    }
    if (t->status.state == AT_TASK_EXITED) {
        snprintf(detail, size, "code %d%s%s", t->status.exit_code, *t->status.message ? ", " : "", t->status.message);
        return;
    }
    snprintf(detail, size, "%s", t->status.state == AT_TASK_RUNNING ? health_name(t->status.health) : t->status.message);
}

/**
 * Prints the tasks; those that have ended only if asked.
 */
static void print_tasks(void) {
    const at_view *view   = at_admin_view();
    size_t         hidden = 0;
    printf("%-36s %-16s %-10s %-20s %s\n", "TASK", "NODE", "STATE", "IMAGE", "DETAIL");

    for (size_t i = 0; i < view->ntasks; i++) {
        const at_task_info *t = &view->tasks[i]->info;
        if (!show_all && at_task_final(t->status.state)) {
            hidden++;
            continue;
        }

        char detail[AT_TEXT_MAX + 32], name[2 * AT_ID_MAX + 2];
        describe(t, detail, sizeof detail);
        snprintf(name, sizeof name, "%s/%s", t->status.task.owner, t->status.task.id);
        const char *state = t->stopping && !at_task_final(t->status.state) ? "stopping" : at_task_state_name(t->status.state);
        printf("%-36s %-16s %-10s %-20s %s\n", name, t->node, state, t->image, detail);
    }

    if (hidden) {
        fflush(stdout);
        fprintf(stderr, "%zu that have ended are not shown; see atlas tasks --all\n", hidden);
    }
    at_admin_finish(0);
}

/**
 * Asks for the masters.
 * @param c  the session
 */
static void ask_masters(at_client *c) {
    at_buf empty = { 0 };
    at_client_send(c, AT_MSG_MASTERS, 0, &empty);
}

/**
 * Prints the masters.
 * @param f  the message, if it is the list
 * @return   nonzero if it was
 */
static int print_masters(const at_frame *f) {
    at_arena       arena = { 0 };
    at_master_list list;
    if (f->type != AT_MSG_MASTERS) {
        return 0;
    }
    if (at_decode_master_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }

    printf("%-20s %-24s %-24s %-7s %s\n", "MASTER", "ADDRESS", "API", "STATUS", "VOTES");
    for (uint32_t i = 0; i < list.nmasters; i++) {
        const at_master *m     = &list.masters[i];
        const char      *state = m->status == AT_MASTER_LEADER ? "leader" : m->status == AT_MASTER_UP ? "up"
                                                                                                      : "down";
        printf("%-20s %-24s %-24s %-7s %s\n", m->id, m->addr, m->api, state, m->voter ? "yes" : "not yet");
    }

    at_arena_free(&arena);
    at_admin_finish(0);
    return 1;
}

/**
 * Asks for the managers.
 * @param c  the session
 */
static void ask_managers(at_client *c) {
    at_buf empty = { 0 };
    at_client_send(c, AT_MSG_MANAGERS, 1, &empty);
}

/**
 * Prints the managers.
 * @param f  the message, if it is the list
 * @return   nonzero if it was
 */
static int print_managers(const at_frame *f) {
    at_arena        arena = { 0 };
    at_manager_list list;
    if (f->type != AT_MSG_MANAGERS) {
        return 0;
    }
    if (at_decode_manager_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }

    printf("%-20s %-10s %7s %9s %13s\n", "MANAGER", "STATUS", "TASKS", "CPU", "MEMORY (MiB)");
    for (uint32_t i = 0; i < list.nmanagers; i++) {
        const at_manager_info *m = &list.managers[i];
        printf("%-20s %-10s %7u %9.2f %13llu\n", m->id, m->connected ? "connected" : "away", m->ntasks, m->used.cpu_milli / 1000.0, (unsigned long long)(m->used.memory >> 20));
    }
    at_arena_free(&arena);
    at_admin_finish(0);
    return 1;
}

/**
 * Adds up what the nodes that are up have and use: only they can run tasks.
 * @param view   the cluster
 * @param total  what they have is added to it
 * @param used   what they use is added to it
 */
static void add_up(const at_view *view, at_resources *total, at_resources *used) {
    for (size_t i = 0; i < view->nnodes; i++) {
        const at_node_info *n = &view->nodes[i]->info;
        if (n->status != AT_NODE_UP) {
            continue;
        }
        total->cpu_milli += n->total.cpu_milli;
        total->memory += n->total.memory;
        used->cpu_milli += n->used.cpu_milli;
        used->memory += n->used.memory;
    }
}

/**
 * Prints how many nodes there are, and how many are in each state other than
 * up, as the web page does. Removed nodes are left out, as by atlas nodes.
 * @param view  the cluster
 */
static void print_node_count(const at_view *view) {
    size_t count[AT_NODE_UNVERIFIED + 1] = { 0 }, all = 0;
    for (size_t i = 0; i < view->nnodes; i++) {
        uint8_t status = view->nodes[i]->info.status;
        if (status == AT_NODE_REMOVED || status < AT_NODE_UP || status > AT_NODE_UNVERIFIED) {
            continue;
        }
        count[status]++;
        all++;
    }

    printf("%zu node%s", all, all == 1 ? "" : "s");
    if (all == 0 || count[AT_NODE_UP] == all) {
        printf("%s\n", all == 0 ? "" : all == 1 ? ", up"
                                                : ", all up");
        return;
    }

    printf(": %zu up", count[AT_NODE_UP]);
    for (int s = AT_NODE_DOWN; s <= AT_NODE_UNVERIFIED; s++) {
        if (!count[s]) {
            continue;
        }
        printf(", %zu %s", count[s], at_node_status_word(s));
    }
    printf("\n");
}

/**
 * Takes one amount from another.
 * @param all   what there is
 * @param used  what is used of it
 * @return      what is left, never less than nothing
 */
static uint64_t left(uint64_t all, uint64_t used) {
    return all > used ? all - used : 0;
}

/**
 * Prints the cluster as one computer: the CPUs and memory of the nodes that
 * are up, added up, with what is used and free; how many tasks run; and how
 * many nodes there are.
 */
static void print_pool(void) {
    const at_view *view  = at_admin_view();
    at_resources   total = { 0 }, used = { 0 };
    size_t         running = 0;
    add_up(view, &total, &used);
    for (size_t i = 0; i < view->ntasks; i++) {
        running += !at_task_final(view->tasks[i]->info.status.state);
    }

    /* CPU in cores and memory in MiB, as atlas nodes shows them. */
    printf("%-14s %10s %10s %10s\n", "", "USED", "TOTAL", "FREE");
    printf("%-14s %10.2f %10.2f %10.2f\n", "CPU", used.cpu_milli / 1000.0, total.cpu_milli / 1000.0, left(total.cpu_milli, used.cpu_milli) / 1000.0);
    printf("%-14s %10llu %10llu %10llu\n", "MEMORY (MiB)", (unsigned long long)(used.memory >> 20), (unsigned long long)(total.memory >> 20),
           (unsigned long long)(left(total.memory, used.memory) >> 20));

    printf("\n%zu running task%s\n", running, running == 1 ? "" : "s");
    print_node_count(view);
    at_admin_finish(0);
}

static const at_command pool     = { .ready = at_admin_watch, .synced = print_pool };
static const at_command nodes    = { .ready = at_admin_watch, .synced = print_nodes };
static const at_command tasks    = { .ready = at_admin_watch, .synced = print_tasks };
static const at_command masters  = { .ready = ask_masters, .message = print_masters };
static const at_command managers = { .ready = ask_managers, .message = print_managers };

/**
 * Reads a command that only looks.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_look_parse(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "nodes") == 0 && argc == 0) {
        return &nodes;
    }
    if (strcmp(name, "pool") == 0 && argc == 0) {
        return &pool;
    }
    if (strcmp(name, "tasks") == 0 && (argc == 0 || (argc == 1 && strcmp(argv[1], "--all") == 0))) {
        show_all = argc;
        return &tasks;
    }

    if (strcmp(name, "masters") == 0 && argc == 0) {
        return &masters;
    }
    if (strcmp(name, "managers") == 0 && argc == 0) {
        return &managers;
    }
    return NULL;
}
