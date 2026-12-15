#include "cli/commands/execution.h"

#include "atlas/state.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

#define CPU_MILLI 100         /* what a task gets */
#define MEMORY    (64u << 20) /* bytes */

enum {
    IMAGE,
    COMMAND,
    OPTIONS
};

/**
 * Finds which option an argument is, written as --NAME=VALUE or --NAME
 * VALUE.
 * @param arg  the argument
 * @param n    set to the length of the option's name
 * @return     IMAGE or COMMAND, or OPTIONS if it is no option
 */
static int option_of(const char *arg, size_t *n) {
    static const char *const names[OPTIONS] = { "--docker-image", "--command" };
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
 * Reads the options of atlas execute.
 * @param argc  number of arguments
 * @param argv  the arguments; the first is "execute"
 * @param o     set to the options
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero if they are valid
 */
int at_execution_parse(int argc, char **argv, at_execution_options *o, char *why, size_t size) {
    memset(o, 0, sizeof *o);
    for (int i = 1; i < argc; i++) {
        size_t       n;
        int          which = option_of(argv[i], &n);
        const char **slot  = which == IMAGE ? &o->image : &o->command;
        if (which == OPTIONS) {
            snprintf(why, size, argv[i][0] == '-' ? "there is no option %s" : "\"%s\" does not belong here", argv[i]);
            return 0;
        }

        /* The value follows the name, or is the next argument. */
        if (argv[i][n] == '=') {
            *slot = argv[i] + n + 1;
            continue;
        }
        if (i + 1 >= argc) {
            snprintf(why, size, "%s needs a value", argv[i]);
            return 0;
        }
        *slot = argv[++i];
    }
    return options_valid(o, why, size);
}

/**
 * Describes the task to run. A command goes to the shell whole, as in
 * Docker's shell form; without one the image runs its own.
 * @param o     the options
 * @param id    the task's ID
 * @param args  room for its arguments, which must stay
 * @param out   set to the task
 */
void at_execution_task(const at_execution_options *o, const char *id, const char *args[3], at_task *out) {
    memset(out, 0, sizeof *out);
    out->id                  = id;
    out->group               = "";
    out->image               = o->image;
    out->resources.cpu_milli = CPU_MILLI;
    out->resources.memory    = MEMORY;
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
 * Chooses where to run a task: the connected node with the most free memory
 * that has room for it.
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
        if (!at_view_fits(v->nodes[i], t) || free_memory <= most) {
            continue;
        }

        most = free_memory;
        best = n->id;
    }
    return best;
}

/**
 * Tells whether a claim that was rejected may fit elsewhere: the node chosen
 * had too little room, or was not up any more, as the view did not show yet.
 * A task of atlas execute has no volumes or ports, so their answers, like all
 * others, are final.
 * @param code  the answer, an at_claim_code
 * @return      nonzero if it is worth choosing again
 */
int at_execution_retry(int code) {
    return code == AT_CLAIM_NO_FIT || code == AT_CLAIM_UNKNOWN_NODE;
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
