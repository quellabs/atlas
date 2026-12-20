/* atlas: look at the cluster, and run and stop tasks by hand. The parts that
 * keep running start here too.
 *
 * This file only reads the arguments and hands them on. parts.c starts the
 * parts that keep running; commands/ has a module for each group of commands,
 * and commands/admin.c is the session with the masters that most of them
 * use. */
#include "cli/commands/accounts.h"
#include "cli/commands/admin.h"
#include "cli/commands/certs.h"
#include "cli/commands/cluster.h"
#include "cli/current.h"
#include "cli/commands/deploy.h"
#include "cli/commands/init.h"
#include "cli/commands/look.h"
#include "cli/commands/membership.h"
#include "cli/commands/recover.h"
#include "cli/commands/stop.h"
#include "cli/commands/execute.h"
#include "cli/commands/identity.h"
#include "cli/commands/tail.h"
#include "cli/commands/upgrade.h"
#include "cli/files.h"
#include "cli/help.h"
#include "cli/parts.h"
#include "core/util.h"
#include "net/program.h"
#include "upgrade/keeper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Reads what comes before the command: only a request for help. Which cluster
 * the command works on comes from atlas cluster.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the index of the command
 */
static int parse_options(int argc, char **argv) {
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        exit(at_help_print(NULL));
    }
    if (argc < 2) {
        at_misuse(AT_HELP, "which command? Such as: atlas nodes");
    }

    if (argv[1][0] == '-') {
        at_misuse(AT_HELP, "%s does not belong before the command: the cluster to work on is chosen with atlas cluster", argv[1]);
    }
    return 1;
}

/**
 * Reads a command that talks to the masters. Exits if it is not valid, and
 * says whether the command exists at all.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command
 */
static const at_command *parse_command(int argc, char **argv) {
    typedef const at_command *parser(int argc, char **argv);
    static parser *const      parsers[]  = { at_look_parse, at_execute_parse, at_stop_parse, at_deploy_parse, at_tail_parse, at_certs_parse, at_membership_parse, at_upgrade_parse, at_accounts_parse };
    static const char *const  commands[] = { "pool", "nodes", "tasks", "masters", "managers", "remove", "cert", "account", "accounts", "services", "status", "logs", "execute", "stop", "deploy", "cluster", "upgrade", "master", "worker", "supervisor", "manager", "dev" };
    for (size_t i = 0; i < sizeof parsers / sizeof *parsers; i++) {
        const at_command *cmd = parsers[i](argc, argv);
        if (cmd) {
            return cmd;
        }
    }

    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if (strcmp(argv[0], commands[i]) != 0) {
            continue;
        }
        at_misuse(AT_HELP, "that is not how to use atlas %s", argv[0]);
    }
    at_misuse(AT_HELP, "there is no command %s", argv[0]);
}

/**
 * Runs a command that has arguments of its own, if it is one: those that need
 * no master, and a recovery, which has a session of its own.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the exit status, or -1 if it is another command
 */
static int run_own(int argc, char **argv) {
    size_t             n;
    const char *const *masters;
    if (strcmp(argv[0], "init") == 0) {
        return at_init_command(argc, argv);
    }
    if (strcmp(argv[0], "admin") == 0) {
        return at_identity_command(argc, argv);
    }

    if (strcmp(argv[0], "recover") == 0) {
        at_current_choose();
        masters = at_current_masters(&n);
        return at_recover_command(argc, argv, masters, n, at_current_tls_dir());
    }

    if (strcmp(argv[0], "version") == 0) {
        at_program_file p;
        at_program_describe(&p);
        printf("Atlas %s, %s\n", p.release, p.platform);
        return 0;
    }
    return -1;
}

/**
 * Runs a command.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the exit status
 */
int main(int argc, char **argv) {
    int part = at_parts_run(argc, argv);
    if (part >= 0) {
        return at_keeper_run(part, argv);
    }

    /* Help is asked for before the arguments are checked. */
    int i = parse_options(argc, argv);
    if (at_help_asked(argc - i - 1, argv + i)) {
        if (at_help_print(argv[i]) != 0) {
            at_misuse(AT_HELP, "there is no command %s", argv[i]);
        }
        return 0;
    }

    int own = run_own(argc - i - 1, argv + i);
    if (own >= 0) {
        return own;
    }

    /* The other commands: cluster only changes the settings on this computer,
     * the rest talk to the masters. */
    if (strcmp(argv[i], "cluster") == 0) {
        return at_cluster_command(argc - i - 1, argv + i);
    }

    const at_command *cmd = parse_command(argc - i - 1, argv + i);
    at_current_choose();
    int status = at_admin_run(cmd);
    at_current_free();
    return status;
}
