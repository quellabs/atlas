#include "cli/parts.h"

#include "cli/config.h"
#include "cli/create.h"
#include "cli/files.h"
#include "cli/programs.h"
#include "core/util.h"
#include "net/instance.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The main function of a part. */
typedef int part_main(int argc, char **argv);

/* A part that keeps running, and how to start it. */
typedef struct {
    const char *name;
    part_main  *run;
    int         manager; /* its name follows "atlas manager" */
} part_entry;

/**
 * Checks whether a part is asked to leave its cluster.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      nonzero if so
 */
static int asks_to_leave(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--leave") == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Makes a manager forget which instance of its cluster it accepted last. Its
 * file says no more than that, so it goes: without it, a manager has accepted
 * nothing yet (manager/client/identity.c).
 * @param path  the file
 */
static void forget_identity(const char *path) {
    if (remove(path) != 0 && errno != ENOENT) {
        at_die("cannot remove %s: %s", path, strerror(errno));
    }
}

/**
 * Makes a part forget which instance of its cluster it belongs to, so that it
 * can join another. See docs/recovery.md.
 * @param part     the part, whose settings have been read
 * @param manager  nonzero for the supervisor or names, which keep less
 * @return         the exit status
 */
static int leave(const char *part, int manager) {
    const char *path = at_config_instance_file(part);
    char        why[512];
    if (!path) {
        printf("Without a folder with settings, a manager keeps no instance: there is nothing to leave.\n");
        return 0;
    }

    /* A worker or a master keeps more than its instance, such as its blocks. */
    if (manager) {
        forget_identity(path);
    } else if (!at_instance_leave(path, why, sizeof why)) {
        at_die("%s", why);
    }
    printf("%s no longer says which instance of the cluster this belongs to. The next master it\n"
           "connects to may lead it.\n",
           path);
    return 0;
}

/**
 * Explains what atlas manager does, other than starting the supervisor or
 * names.
 * @return  the exit status
 */
static int manager_usage(void) {
    printf("usage: atlas manager supervisor ...   keeps the services running\n"
           "       atlas manager names ...        lets services find each other by name\n"
           "       atlas manager --create-config NAME [--master ADDR]\n"
           "\n");

    printf("The last makes a folder for a manager of your own: a program, in any language, that\n"
           "decides what runs, through a master's API. Its config.json says the manager's ID, the\n"
           "folder with its certificate, and the master it reaches; without --master, 127.0.0.1:7401.\n"
           "The manager reads it itself, and is started however its operator likes: see\n"
           "docs/managers.md.\n");
    return 0;
}

/**
 * Handles atlas manager with something else than the supervisor or names:
 * making a folder for a manager of one's own, or explaining that.
 * @param argc  number of arguments
 * @param argv  "manager", and the rest
 * @return      the exit status
 */
static int run_manager(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command("manager", argc - 1, argv + 1);
    }
    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        return manager_usage();
    }
    at_misuse("atlas manager --help", "which manager? Atlas has atlas manager supervisor and atlas manager names. A manager of your own runs by itself, with a folder from atlas manager --create-config NAME");
}

/**
 * Starts one of the parts that keep running, or makes a folder with settings
 * for it. Only atlas dev has no such folder.
 * @param p     the part
 * @param argc  number of arguments
 * @param argv  the part's name, and its arguments
 * @return      the exit status
 */
static int start_part(const part_entry *p, int argc, char **argv) {
    if (p->run == at_dev_main) {
        return p->run(argc, argv);
    }
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command(p->name, argc - 1, argv + 1);
    }

    argv = at_config_args(p->name, &argc, argv);
    if (asks_to_leave(argc, argv)) {
        return leave(p->name, p->manager);
    }
    at_install_start();
    at_keeper_child();
    return p->run(argc, argv);
}

/**
 * Runs one of the parts that keep running, if that is what is asked.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status, or -1 if it is another command
 */
int at_parts_run(int argc, char **argv) {
    static const part_entry parts[] = {
        { "master",     at_master_main,     0 },
        { "worker",     at_worker_main,     0 },
        { "supervisor", at_supervisor_main, 1 },
        { "names",      at_names_main,      1 },
        { "dev",        at_dev_main,        0 },
    };

    /* A manager's name follows: the supervisor or names. */
    int manager = argc > 1 && strcmp(argv[1], "manager") == 0;
    if (manager) {
        argc--;
        argv++;
    }
    if (manager && (argc < 2 || (strcmp(argv[1], "supervisor") != 0 && strcmp(argv[1], "names") != 0))) {
        return run_manager(argc, argv);
    }

    for (size_t i = 0; argc > 1 && i < sizeof parts / sizeof *parts; i++) {
        if (strcmp(argv[1], parts[i].name) != 0 || manager != parts[i].manager) {
            continue;
        }
        at_log_as(parts[i].name);
        return start_part(&parts[i], argc - 1, argv + 1);
    }
    return -1;
}
