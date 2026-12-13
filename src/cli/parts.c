#include "cli/parts.h"

#include "cli/config.h"
#include "cli/create.h"
#include "cli/files.h"
#include "cli/programs.h"
#include "core/util.h"
#include "net/instance.h"
#include "upgrade/install.h"
#include "upgrade/keeper.h"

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
 * Checks whether a part is asked to leave its cluster. What follows "--" is
 * the program that a manager runs, and has its own options.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      nonzero if so
 */
static int asks_to_leave(int argc, char **argv) {
    for (int i = 1; i < argc && strcmp(argv[i], "--") != 0; i++) {
        if (strcmp(argv[i], "--leave") == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Makes a part forget which instance of its cluster it belongs to, so that it
 * can join another. See docs/recovery.md.
 * @param part  the part, whose settings have been read
 * @return      the exit status
 */
static int leave(const char *part) {
    const char *path = at_config_instance_file(part);
    char        why[512];
    if (!path) {
        printf("Without a folder with settings, a manager keeps no instance: there is nothing to leave.\n");
        return 0;
    }

    if (!at_instance_leave(path, why, sizeof why)) {
        at_die("%s", why);
    }
    printf("%s no longer says which instance of the cluster this belongs to. The next master it\n"
           "connects to may lead it.\n",
           path);
    return 0;
}

/**
 * Finds the folder with settings of a manager of one's own, and reads them.
 * @param argc  number of arguments, updated
 * @param argv  the arguments, replaced if there is a folder
 * @return      the folder, or NULL if the manager is named instead
 */
static const char *manager_folder(int *argc, char ***argv) {
    char       *config = at_path_join((*argv)[1], "config.json");
    const char *folder = at_path_exists(config) ? (*argv)[1] : NULL;
    free(config);
    if (folder) {
        *argv = at_config_args("manager", argc, *argv);
    }
    return folder;
}

/**
 * Runs a manager of one's own.
 * @param argc  number of arguments
 * @param argv  "manager", its name or its folder with settings, and the rest
 * @return      the exit status
 */
static int run_manager(int argc, char **argv) {
    const char *help = "atlas manager --help";
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command("manager", argc - 1, argv + 1);
    }
    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        return at_manager_main(argc, argv, NULL);
    }
    at_log_as("manager");
    if (argc < 2 || argv[1][0] == '-') {
        at_misuse(help, "which manager? Such as: atlas manager supervisor, or atlas manager batch -- python batch.py");
    }

    const char *folder = manager_folder(&argc, &argv);
    if (asks_to_leave(argc, argv)) {
        return leave("manager");
    }
    if (!folder && !at_id_valid(argv[1])) {
        at_misuse(help, "\"%s\" is not a folder with settings, nor a name for a manager, of small letters, digits, dots and dashes", argv[1]);
    }

    at_install_start();
    at_keeper_child();
    return at_manager_main(argc, argv, folder);
}

/**
 * Starts one of the parts that keep running, or makes a folder with settings
 * for it. Only atlas dev has no such folder.
 * @param name     the part
 * @param main_of  its own main function
 * @param argc     number of arguments
 * @param argv     the part's name, and its arguments
 * @return         the exit status
 */
static int start_part(const char *name, part_main *main_of, int argc, char **argv) {
    if (main_of == at_dev_main) {
        return main_of(argc, argv);
    }
    if (argc > 1 && strcmp(argv[1], "--create-config") == 0) {
        return at_create_command(name, argc - 1, argv + 1);
    }

    argv = at_config_args(name, &argc, argv);
    if (asks_to_leave(argc, argv)) {
        return leave(name);
    }
    at_install_start();
    at_keeper_child();
    return main_of(argc, argv);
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

    /* A manager's name follows; one that Atlas does not have is the person's own. */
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
        return start_part(parts[i].name, parts[i].run, argc - 1, argv + 1);
    }
    return -1;
}
