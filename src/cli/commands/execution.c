#include "cli/commands/execution.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CPU_MILLI 100         /* what a task gets */
#define MEMORY    (64u << 20) /* bytes */

enum {
    IMAGE,
    COMMAND,
    MOUNT,
    OPTIONS
};

/**
 * Finds which option an argument is, written as --NAME=VALUE or --NAME
 * VALUE.
 * @param arg  the argument
 * @param n    set to the length of the option's name
 * @return     IMAGE, COMMAND or MOUNT, or OPTIONS if it is no option
 */
static int option_of(const char *arg, size_t *n) {
    static const char *const names[OPTIONS] = { "--docker-image", "--command", "--mount" };
    for (int i = 0; i < OPTIONS; i++) {
        *n = strlen(names[i]);
        if (strncmp(arg, names[i], *n) == 0 && (arg[*n] == '=' || arg[*n] == 0)) {
            return i;
        }
    }
    return OPTIONS;
}

/**
 * Checks that what was given is something.
 * @param o     the options
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero if they are valid
 */
static int options_valid(const at_execution_options *o, char *why, size_t size) {
    if (!o->image || !*o->image) {
        snprintf(why, size, "atlas execute needs --docker-image, such as --docker-image=ubuntu:latest");
        return 0;
    }
    if (o->command && !*o->command) {
        snprintf(why, size, "--command is empty");
        return 0;
    }
    return 1;
}

/**
 * Adds a mount, given as VOLUME:PATH[:ro].
 * @param o     the options
 * @param s     the mount
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero if it is valid
 */
static int add_mount(at_execution_options *o, const char *s, char *why, size_t size) {
    if (o->nmounts == AT_MAX_MOUNTS) {
        snprintf(why, size, "a task has at most %d mounts", AT_MAX_MOUNTS);
        return 0;
    }
    if (!at_parse_mount(s, &o->mounts[o->nmounts])) {
        snprintf(why, size, "\"%s\" is not a mount: write VOLUME:PATH, such as data:/app/data, or VOLUME:PATH:ro to only read it", s);
        return 0;
    }
    o->nmounts++;
    return 1;
}

/**
 * Takes the value of an option.
 * @param o      the options
 * @param which  the option: IMAGE, COMMAND or MOUNT
 * @param v      its value
 * @param why    set to what is wrong
 * @param size   room in why
 * @return       nonzero if it is valid
 */
static int take(at_execution_options *o, int which, const char *v, char *why, size_t size) {
    if (which == IMAGE) {
        o->image = v;
        return 1;
    }
    if (which == COMMAND) {
        o->command = v;
        return 1;
    }
    return add_mount(o, v, why, size);
}

/**
 * Reads the options of atlas execute.
 * @param argc  number of arguments
 * @param argv  the arguments; the first is "execute"
 * @param o     set to the options, to be freed with at_execution_free
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero if they are valid
 */
int at_execution_parse(int argc, char **argv, at_execution_options *o, char *why, size_t size) {
    memset(o, 0, sizeof *o);
    for (int i = 1; i < argc; i++) {
        size_t n;
        int    which = option_of(argv[i], &n);
        if (which == OPTIONS) {
            snprintf(why, size, argv[i][0] == '-' ? "there is no option %s" : "\"%s\" does not belong here", argv[i]);
            return 0;
        }

        /* The value follows the name, or is the next argument. */
        const char *v = argv[i][n] == '=' ? argv[i] + n + 1 : NULL;
        if (!v && i + 1 >= argc) {
            snprintf(why, size, "%s needs a value", argv[i]);
            return 0;
        }
        if (!take(o, which, v ? v : argv[++i], why, size)) {
            return 0;
        }
    }
    return options_valid(o, why, size);
}

/**
 * Frees what reading the options made.
 * @param o  the options
 */
void at_execution_free(at_execution_options *o) {
    for (uint32_t i = 0; i < o->nmounts; i++) {
        free((char *)(uintptr_t)o->mounts[i].volume);
        free((char *)(uintptr_t)o->mounts[i].path);
    }
    o->nmounts = 0;
}

/**
 * Describes the task to run. A command goes to the shell whole, as in
 * Docker's shell form; without one the image runs its own.
 * @param o     the options, whose mounts the task uses
 * @param id    the task's ID
 * @param args  room for its arguments, which must stay
 * @param out   set to the task
 */
void at_execution_task(at_execution_options *o, const char *id, const char *args[3], at_task *out) {
    memset(out, 0, sizeof *out);
    out->id                  = id;
    out->group               = "";
    out->image               = o->image;
    out->resources.cpu_milli = CPU_MILLI;
    out->resources.memory    = MEMORY;

    out->mounts  = o->nmounts ? o->mounts : NULL;
    out->nmounts = o->nmounts;
    if (!o->command) {
        return;
    }

    args[0]    = "/bin/sh";
    args[1]    = "-c";
    args[2]    = o->command;
    out->args  = args;
    out->nargs = 3;
}

/**
 * Makes a new ID for a task: x- and 16 hexadecimal digits.
 * @param out  set to the ID
 */
void at_execution_new_id(char out[AT_ID_MAX + 1]) {
    snprintf(out, AT_ID_MAX + 1, "x-%016llx", (unsigned long long)at_random64());
}

/**
 * Chooses where to run a task: of the connected nodes that have its volumes
 * and room for it, the one with the most free memory.
 * @param v  the cluster as the master told it
 * @param t  the task
 * @return   the node's ID, or NULL if it fits nowhere
 */
const char *at_execution_choose(const at_view *v, const at_task *t) {
    const char *best = NULL;
    uint64_t    most = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        const at_node_info *n           = &v->nodes[i]->info;
        uint64_t            free_memory = n->total.memory - n->used.memory;
        if (!at_view_has_volumes(v->nodes[i], t) || !at_view_fits(v->nodes[i], t) || free_memory <= most) {
            continue;
        }

        most = free_memory;
        best = n->id;
    }
    return best;
}

/**
 * Says why a task fits on no node, in the supervisor's words: the volumes
 * first, as no room elsewhere would help with those.
 * @param v     the cluster as the master told it
 * @param t     the task
 * @param out   set to the reason
 * @param size  room in out
 */
void at_execution_why_not(const at_view *v, const at_task *t, char *out, size_t size) {
    const char *volume = at_view_missing_volume(v, t);
    size_t      with   = 0;
    for (size_t i = 0; i < v->nnodes; i++) {
        with += at_view_has_volumes(v->nodes[i], t) != 0;
    }

    if (volume) {
        snprintf(out, size, "no connected node has the volume %s", volume);
        return;
    }
    if (t->nmounts && !with) {
        snprintf(out, size, "no connected node has all the volumes it needs");
        return;
    }
    snprintf(out, size, "no connected node has room for this task");
}

/**
 * Tells whether a claim that was rejected may fit elsewhere: the node chosen
 * had too little room, was not up any more, or no longer had the volumes, as
 * the view did not show yet. A task of atlas execute has no ports, so that
 * answer, like all others, is final.
 * @param code  the answer, an at_claim_code
 * @return      nonzero if it is worth choosing again
 */
int at_execution_retry(int code) {
    return code == AT_CLAIM_NO_FIT || code == AT_CLAIM_UNKNOWN_NODE || code == AT_CLAIM_NO_VOLUME;
}

/**
 * Tells the exit status for a task that has ended: its exit code, or 1 if it
 * did not run as it should.
 * @param s  how it ended
 * @return   the exit status
 */
int at_execution_status(const at_task_status *s) {
    return s->state == AT_TASK_EXITED ? s->exit_code : 1;
}
