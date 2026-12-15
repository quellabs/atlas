/* atlas: look at the cluster, and run and stop tasks by hand. The parts that
 * keep running start here too.
 *
 * This file only reads the arguments and hands them on. parts.c starts the
 * parts that keep running; commands/ has a module for each group of commands,
 * and commands/admin.c is the session with the masters that most of them
 * use. */
#include "cli/commands/admin.h"
#include "cli/commands/certs.h"
#include "cli/commands/connect.h"
#include "cli/commands/deploy.h"
#include "cli/commands/init.h"
#include "cli/commands/look.h"
#include "cli/commands/membership.h"
#include "cli/commands/recover.h"
#include "cli/commands/run.h"
#include "cli/commands/tail.h"
#include "cli/commands/upgrade.h"
#include "cli/files.h"
#include "cli/parts.h"
#include "core/util.h"
#include "net/program.h"
#include "upgrade/keeper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Explains the commands.
 * @param out  where to
 */
static void print_usage(FILE *out) {
    fprintf(out, "usage: atlas [--master ADDR]... [--tls DIR] COMMAND\n");

    fprintf(out, "\n"
                 "Clusters, on your own computer:\n"
                 "  init NAME YOU              make the CA of the cluster NAME, and your identity in it;\n"
                 "                             again with another YOU, an identity for another admin\n"
                 "  connect ADDR NAME [--tls DIR]\n"
                 "                             the masters of NAME are at ADDR: make it the current\n"
                 "                             cluster, which all commands work on. DIR has your\n"
                 "                             certificate, if atlas init made it elsewhere\n");

    fprintf(out, "  connect NAME               make another cluster that you know the current one\n"
                 "  connect NAME --leave       forget which instance of NAME it is, after a new start\n"
                 "  connect                    which clusters you know, and which is current\n");

    fprintf(out, "\n"
                 "Services, which keep running:\n"
                 "  deploy [--no-wait] [--replace] FILE [ID]\n"
                 "                             run these services and no others, and wait until they\n"
                 "                             do; ID is their supervisor's, default services; with\n"
                 "                             --replace even if they were changed on the web page\n");

    fprintf(out, "  password [ID]              set the password of the web page; ID as for services\n"
                 "  status [ID]                how the services are doing\n"
                 "  logs [--lines N] NAME      what a service or task has written; default 100 lines\n"
                 "  services [ID]              print what was deployed\n");

    fprintf(out, "\n"
                 "Tasks, which run once:\n"
                 "  run [options] IMAGE [ARG]...\n"
                 "      --name ID              default: random\n"
                 "      --node NODE            default: the one with the most free memory\n");

    fprintf(out, "      --cpu N                default 0.1\n"
                 "      --memory SIZE          default 64m\n"
                 "      --port HOST:CONTAINER[/udp][/local]\n"
                 "                             local: only that machine can reach it\n"
                 "      --mount VOLUME:PATH[:ro]\n"
                 "      --stop-timeout SECS    default 10\n"
                 "      --env NAME=VALUE\n"
                 "      --wait                 until it has ended, and exit with its code\n");

    fprintf(out, "  stop TASK                  as shown by atlas tasks\n"
                 "  tasks [--all]              list the tasks; with --all also those that ended\n");

    fprintf(out, "\n"
                 "The cluster:\n"
                 "  nodes                      list the nodes\n"
                 "  nodes trust ID [--yes]     take over the containers of an unverified node, after\n"
                 "                             a recovery: see docs/recovery.md\n"
                 "  masters                    list the masters\n"
                 "  managers                   list the managers, and what they use\n");

    fprintf(out, "  remove node ID             forget a machine that is gone; its tasks are lost\n"
                 "  remove master ID           take a master out; a new one joins by itself\n"
                 "  remove manager ID          stop the tasks of a manager that is gone, and forget it\n"
                 "  cert block ID              one was lost or stolen: none that was made for ID until\n"
                 "                             now works any more; a new one does\n"
                 "  cert unblock ID\n"
                 "  cert blocked [--all]       which are; with --all everything that was done\n");

    fprintf(out, "  upgrade FILE               replace Atlas on all servers by the program FILE, one\n"
                 "                             server at a time, signed with the cluster's CA\n"
                 "  upgrade                    which Atlas every server has\n"
                 "  recover ADDR [--yes]       the masters are lost: make the one at ADDR lead the\n"
                 "                             cluster again, with the CA's key; see docs/recovery.md\n"
                 "  recover [ADDR] --done      the recovery is done: accept claims again\n"
                 "  version                    which Atlas this is\n");

    fprintf(out, "\n"
                 "These keep running, on servers:\n"
                 "  master FOLDER              keeps the state of the cluster\n"
                 "  worker FOLDER              runs containers\n"
                 "  manager supervisor FOLDER  keeps the services running\n"
                 "  manager names FOLDER       lets services find each other by name\n");

    fprintf(out, "The FOLDER has its settings. These make one of the current cluster, to copy to the\n"
                 "server:\n"
                 "  master --create-config NAME [--new-cluster] [--address ADDR]\n"
                 "  worker --create-config NAME\n"
                 "  manager supervisor --create-config services\n"
                 "  manager names --create-config names-1 ADDRESS --forward ADDRESS\n"
                 "  manager --create-config NAME   a manager of your own, which starts itself; see\n"
                 "                                 atlas manager --help\n");

    fprintf(out, "For their options: atlas worker --help, and so on. All three, to try Atlas on this\n"
                 "machine, without a FOLDER: atlas dev [WORKER OPTION]...\n"
                 "\n"
                 "For scripts: --master and --tls, or ATLAS_MASTER (separated by commas) and ATLAS_TLS,\n"
                 "go before the current cluster.\n");
}

/**
 * Reads the options before the command.
 * @param argc  number of arguments
 * @param argv  the arguments
 * @return      the index of the command
 */
static int parse_options(int argc, char **argv) {
    static const char *const options[] = { "--master", "--tls", NULL };
    int                      i         = 1;
    for (; i < argc && argv[i][0] == '-'; i += 2) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            exit(0);
        }

        if (i + 1 == argc) {
            at_bad_option(AT_HELP, options, argv[i], NULL);
        } else if (strcmp(argv[i], "--master") == 0) {
            at_connect_add_masters(argv[i + 1]);
        } else if (strcmp(argv[i], "--tls") == 0) {
            at_connect_set_tls(argv[i + 1]);
        } else {
            at_bad_option(AT_HELP, options, argv[i], argv[i + 1]);
        }
    }

    if (i >= argc) {
        print_usage(stderr);
        exit(2);
    }
    return i;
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
    static parser *const      parsers[]  = { at_look_parse, at_run_parse, at_deploy_parse, at_tail_parse, at_certs_parse, at_membership_parse, at_upgrade_parse };
    static const char *const  commands[] = { "nodes", "tasks", "masters", "managers", "remove", "cert", "services", "status", "logs", "run", "stop", "deploy", "connect", "password", "upgrade", "master", "worker", "manager", "dev" };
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
    if (strcmp(argv[0], "recover") == 0) {
        at_connect_choose();
        masters = at_connect_masters(&n);
        return at_recover_command(argc, argv, masters, n, at_connect_tls_dir());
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

    int i   = parse_options(argc, argv);
    int own = run_own(argc - i - 1, argv + i);
    if (own >= 0) {
        return own;
    }

    /* The other commands: connect only changes the settings on this computer,
     * the rest talk to the masters. */
    if (i + 1 < argc && strcmp(argv[i + 1], "--help") == 0) {
        print_usage(stdout);
        exit(0);
    }
    if (strcmp(argv[i], "connect") == 0) {
        return at_connect_command(argc - i - 1, argv + i);
    }

    const at_command *cmd = parse_command(argc - i - 1, argv + i);
    at_connect_choose();
    int status = at_admin_run(cmd);
    at_connect_free();
    return status;
}
