/* The help of every command, in one layout: sections with a heading in
 * capitals, their content indented by three spaces, lists in two columns, and
 * lines of at most about 80 characters. */
#include "cli/help.h"

#include <stdio.h>
#include <string.h>

/* The last line of every OPTIONS section. */
#define HELP_LINE "   --help, -h      Show this help.\n"

static const char overview[] =
    "DESCRIPTION:\n"
    "   Atlas makes a group of machines look like one large computer, on which\n"
    "   independent applications run. The atlas command sets up clusters, runs\n"
    "   services and tasks, and looks after the cluster. On servers, it runs the\n"
    "   parts of Atlas.\n"
    "\n"
    "   Commands work on the current cluster, which atlas cluster chooses. Run\n"
    "   atlas COMMAND --help for more about a command.\n"
    "\n"
    "USAGE:\n"
    "   atlas COMMAND [ARGUMENT]...\n"
    "\n"
    "CLUSTERS:\n"
    "   init            Make the CA of a cluster.\n"
    "   cluster         Say where a cluster is, and make it the current one.\n"
    "   admin           Make an admin's identity, or take one.\n"
    "\n"
    "SERVICES:\n"
    "   deploy          Run the services in a file, and wait until they run.\n"
    "   status          Show how the services are doing.\n"
    "   services        Show what was deployed.\n"
    "   logs            Show what a service or task has written.\n"
    "\n"
    "TASKS:\n"
    "   execute         Run one container once, and wait until it has ended.\n"
    "   tasks           List the tasks.\n"
    "   stop            Stop a task.\n"
    "\n"
    "THE CLUSTER:\n"
    "   pool            Show the cluster as one computer: CPUs, memory, tasks.\n"
    "   nodes           List the nodes, or trust one after a recovery.\n"
    "   masters         List the masters.\n"
    "   managers        List the managers, and what they use.\n"
    "   remove          Take a node, a master or a manager out of the cluster.\n"
    "   cert            Block or unblock certificates.\n"
    "   account         Add or remove an account of the web page.\n"
    "   accounts        List the accounts of the web page.\n"
    "   upgrade         Replace Atlas on all servers, or show which one they have.\n"
    "   recover         Make one master lead again, after the masters were lost.\n"
    "   version         Show which Atlas this is.\n"
    "\n"
    "PARTS:\n"
    "   master          Run a master, which keeps the state of the cluster.\n"
    "   worker          Run a worker, which runs containers.\n"
    "   supervisor      Run a supervisor, which keeps the services running.\n"
    "   manager         Make a folder for a manager of your own.\n"
    "   dev             Run a master, a worker and a supervisor on this machine.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char init_help[] =
    "DESCRIPTION:\n"
    "   Makes the CA of the cluster NAME, in the folder ca-NAME, and remembers\n"
    "   where it is. The CA's key makes every certificate of the cluster: keep the\n"
    "   folder on this computer, and safe.\n"
    "\n"
    "   A ca-NAME that is there already is kept, if it is the CA of NAME.\n"
    "\n"
    "USAGE:\n"
    "   atlas init NAME\n"
    "\n"
    "ARGUMENTS:\n"
    "   NAME            The name of the cluster: small letters, digits, dots and\n"
    "                   dashes.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas init prod\n";

static const char cluster_help[] =
    "DESCRIPTION:\n"
    "   Remembers where the masters of a cluster are, and makes it the current\n"
    "   cluster: every atlas command on this computer works on it. Nothing is\n"
    "   sent; the commands that need the cluster check it when they connect.\n"
    "\n"
    "   Without --master, makes a cluster that this computer knows the current\n"
    "   one. Without a name, lists the clusters that this computer knows; the\n"
    "   current one has a star.\n"
    "\n"
    "USAGE:\n"
    "   atlas cluster NAME --master ADDR\n"
    "   atlas cluster NAME\n"
    "   atlas cluster NAME --leave\n"
    "   atlas cluster\n"
    "\n"
    "ARGUMENTS:\n"
    "   NAME            The name of the cluster.\n"
    "\n"
    "OPTIONS:\n"
    "   --master ADDR   A master of the cluster, with its port. Commands start\n"
    "                   there, and learn where the others are.\n"
    "   --leave         Forget which instance of the cluster it is, after it was\n"
    "                   started anew: the next master that commands reach may\n"
    "                   lead it. See docs/recovery.md.\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas cluster prod --master 10.0.0.1:7400\n"
    "   atlas cluster staging\n";

static const char admin_help[] =
    "DESCRIPTION:\n"
    "   Makes the identity of an admin of the current cluster, with its CA, or\n"
    "   takes one that was made on another computer.\n"
    "\n"
    "   The first identity made in a cluster is yours: the commands on this\n"
    "   computer use it. Others are for other admins, to give to them; each takes\n"
    "   theirs with --use.\n"
    "\n"
    "USAGE:\n"
    "   atlas admin --create NAME\n"
    "   atlas admin --use DIR\n"
    "\n"
    "OPTIONS:\n"
    "   --create NAME   Make the identity of the admin NAME, in the folder\n"
    "                   NAME-CLUSTER. Needs the CA of the current cluster.\n"
    "   --use DIR       Use the identity in DIR from now on, in place of the one\n"
    "                   that this computer had for the current cluster.\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas admin --create alice\n"
    "   atlas admin --use bob-prod\n";

static const char deploy_help[] =
    "DESCRIPTION:\n"
    "   Hands the services in FILE to their supervisor, and waits until they run.\n"
    "   An update replaces one copy at a time, and stops as soon as a new copy is\n"
    "   not healthy.\n"
    "\n"
    "USAGE:\n"
    "   atlas deploy [--no-wait] [--replace] [--prune] FILE [ID]\n"
    "\n"
    "ARGUMENTS:\n"
    "   FILE            The services, in JSON: see docs/services.md.\n"
    "   ID              Their supervisor; default services.\n"
    "\n"
    "OPTIONS:\n"
    "   --no-wait       Do not wait until they run.\n"
    "   --replace       Also replace services that were changed on the web page.\n"
    "   --prune         Remove the services that are not in FILE.\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas deploy services.json\n"
    "   atlas deploy --prune services.json batch\n";

static const char status_help[] =
    "DESCRIPTION:\n"
    "   Shows how the services of a supervisor are doing.\n"
    "\n"
    "USAGE:\n"
    "   atlas status [ID]\n"
    "\n"
    "ARGUMENTS:\n"
    "   ID              The supervisor; default services.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char services_help[] =
    "DESCRIPTION:\n"
    "   Prints what was deployed to a supervisor, as JSON that atlas deploy takes.\n"
    "\n"
    "USAGE:\n"
    "   atlas services [ID]\n"
    "\n"
    "ARGUMENTS:\n"
    "   ID              The supervisor; default services.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas services >services.json\n";

static const char logs_help[] =
    "DESCRIPTION:\n"
    "   Shows what a service or a task has written.\n"
    "\n"
    "USAGE:\n"
    "   atlas logs [--lines N] NAME\n"
    "\n"
    "ARGUMENTS:\n"
    "   NAME            A service, or a task as OWNER/ID or ID, as atlas tasks\n"
    "                   shows it.\n"
    "\n"
    "OPTIONS:\n"
    "   --lines N       How many lines, from 1 to 10000; default 100.\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas logs web\n"
    "   atlas logs --lines 500 cli/x-4f0c2a9b1d3e5f67\n";

static const char execute_help[] =
    "DESCRIPTION:\n"
    "   Runs IMAGE once, in one container, with 0.1 CPU and 64 MiB, on the node\n"
    "   with the most free memory that offers the volumes. Waits until it has\n"
    "   ended, and exits with its exit code, or 1 if it ended otherwise.\n"
    "\n"
    "   If interrupted, the task goes on. Atlas does not start it again when it\n"
    "   ends: what has to stay up is a service.\n"
    "\n"
    "USAGE:\n"
    "   atlas execute --image=IMAGE [--command=COMMAND]\n"
    "                 [--mount=VOLUME:PATH[:ro]]...\n"
    "\n"
    "OPTIONS:\n"
    "   --image=IMAGE              The image to run, such as nginx:1.29.\n"
    "   --command=COMMAND          What to run in it, by /bin/sh -c; default the\n"
    "                              image's own command.\n"
    "   --mount=VOLUME:PATH[:ro]   Mount a volume that a node offers at PATH;\n"
    "                              with :ro only to read it. May be repeated.\n"
    "   --help, -h                 Show this help.\n"
    "\n"
    "   Each option can also be given as --NAME VALUE.\n"
    "\n"
    "EXAMPLES:\n"
    "   atlas execute --image=ubuntu:latest --command=\"echo hello\"\n"
    "   atlas execute --image=my-app --mount=data:/app/data\n";

static const char stop_help[] =
    "DESCRIPTION:\n"
    "   Stops a task, and waits until it has ended.\n"
    "\n"
    "USAGE:\n"
    "   atlas stop TASK\n"
    "\n"
    "ARGUMENTS:\n"
    "   TASK            The task as OWNER/ID, as atlas tasks shows it.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas stop cli/x-4f0c2a9b1d3e5f67\n";

static const char tasks_help[] =
    "DESCRIPTION:\n"
    "   Lists the tasks, with the node that each runs on, and its state.\n"
    "\n"
    "USAGE:\n"
    "   atlas tasks [--all]\n"
    "\n"
    "OPTIONS:\n"
    "   --all           Also the tasks that have ended.\n" HELP_LINE;

static const char pool_help[] =
    "DESCRIPTION:\n"
    "   Shows the cluster as one computer, as the web page does: the CPUs and\n"
    "   memory of the nodes that are up, added up, with what is used and free;\n"
    "   how many tasks are running; and how many nodes there are, and in which\n"
    "   state.\n"
    "\n"
    "USAGE:\n"
    "   atlas pool\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char nodes_help[] =
    "DESCRIPTION:\n"
    "   Lists the nodes, with their state, and the CPU, memory, ports and volumes\n"
    "   that each has and uses.\n"
    "\n"
    "   With trust, takes over the containers of a node that could not show where\n"
    "   they come from, after a recovery: see docs/recovery.md. It asks first.\n"
    "\n"
    "USAGE:\n"
    "   atlas nodes\n"
    "   atlas nodes trust ID [--yes]\n"
    "\n"
    "OPTIONS:\n"
    "   --yes           Do not ask first.\n" HELP_LINE;

static const char masters_help[] =
    "DESCRIPTION:\n"
    "   Lists the masters, with their addresses, and which one leads.\n"
    "\n"
    "USAGE:\n"
    "   atlas masters\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char managers_help[] =
    "DESCRIPTION:\n"
    "   Lists the managers, whether they are connected, and what they use.\n"
    "\n"
    "USAGE:\n"
    "   atlas managers\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char remove_help[] =
    "DESCRIPTION:\n"
    "   Takes a part out of the cluster, on purpose.\n"
    "\n"
    "USAGE:\n"
    "   atlas remove node ID\n"
    "   atlas remove master ID\n"
    "   atlas remove manager ID\n"
    "\n"
    "COMMANDS:\n"
    "   node ID         Forget a machine that is gone; its tasks are lost.\n"
    "   master ID       Take a master out; a new one joins by itself.\n"
    "   manager ID      Stop the tasks of a manager that is gone, and forget it.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char cert_help[] =
    "DESCRIPTION:\n"
    "   Blocks the certificates of an ID, when one was lost or stolen, and shows\n"
    "   which are blocked. See docs/security.md.\n"
    "\n"
    "USAGE:\n"
    "   atlas cert block ID\n"
    "   atlas cert unblock ID\n"
    "   atlas cert blocked [--all]\n"
    "\n"
    "COMMANDS:\n"
    "   block ID        None that was made for ID until now works any more; a\n"
    "                   new one does.\n"
    "   unblock ID      Undo a block.\n"
    "   blocked         Which IDs are blocked.\n"
    "\n"
    "OPTIONS:\n"
    "   --all           With blocked: everything that was done.\n" HELP_LINE;

static const char account_help[] =
    "DESCRIPTION:\n"
    "   Adds an account that logs in to the web page, or removes one. Adding one\n"
    "   asks for its password, twice at a keyboard, or else reads the first line\n"
    "   of what comes in; adding one that is there gives it a new password. The\n"
    "   password is scrambled on this computer. Every account may do everything\n"
    "   on the page. See docs/web.md.\n"
    "\n"
    "USAGE:\n"
    "   atlas account add NAME\n"
    "   atlas account remove NAME\n"
    "\n"
    "COMMANDS:\n"
    "   add NAME        Add the account NAME, or give it a new password.\n"
    "   remove NAME     Remove it: it cannot log in any more, and its sessions\n"
    "                   end.\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char accounts_help[] =
    "DESCRIPTION:\n"
    "   Lists the accounts that log in to the web page.\n"
    "\n"
    "USAGE:\n"
    "   atlas accounts\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char upgrade_help[] =
    "DESCRIPTION:\n"
    "   Replaces Atlas on all servers by the program FILE, one server at a time,\n"
    "   while the containers keep running. FILE is signed with the CA of the\n"
    "   current cluster, which this computer must have. Where the new program does\n"
    "   not work, the old one is put back, and the upgrade stops.\n"
    "\n"
    "   Without FILE, shows which Atlas every server has. See docs/upgrade.md.\n"
    "\n"
    "USAGE:\n"
    "   atlas upgrade FILE\n"
    "   atlas upgrade\n"
    "\n"
    "OPTIONS:\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas upgrade ./atlas-new\n";

static const char recover_help[] =
    "DESCRIPTION:\n"
    "   The masters of the cluster are lost: makes the master at ADDR lead the\n"
    "   cluster again, with the CA's key. Claims are refused until the recovery\n"
    "   is done. See docs/recovery.md.\n"
    "\n"
    "USAGE:\n"
    "   atlas recover --master ADDR [--yes]\n"
    "   atlas recover [--master ADDR] --done\n"
    "\n"
    "OPTIONS:\n"
    "   --master ADDR   The master that is to lead, with its port.\n"
    "   --yes           Do not ask whether the other machines and the old masters\n"
    "                   are off.\n"
    "   --done          The recovery is done: accept claims again.\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas recover --master 10.0.0.5:7400\n"
    "   atlas recover --done\n";

static const char version_help[] =
    "DESCRIPTION:\n"
    "   Shows which Atlas this is, and for which platform.\n"
    "\n"
    "USAGE:\n"
    "   atlas version\n"
    "\n"
    "OPTIONS:\n" HELP_LINE;

static const char master_help[] =
    "DESCRIPTION:\n"
    "   Runs a master, which keeps the state of the cluster, with the settings in\n"
    "   FOLDER/config.json. With --create-config, makes such a folder of the\n"
    "   current cluster instead, to copy to a server. Its config.json lists every\n"
    "   setting, with those that keep their default commented out.\n"
    "\n"
    "   Without a folder, it runs on this machine only, without certificates, and\n"
    "   starts a new cluster if it has no journal yet.\n"
    "\n"
    "USAGE:\n"
    "   atlas master [FOLDER]\n"
    "   atlas master FOLDER --leave\n"
    "   atlas master --create-config NAME [--new-cluster]\n"
    "\n"
    "OPTIONS:\n"
    "   --create-config NAME   Make the folder NAME.\n"
    "   --new-cluster          With --create-config: it starts the cluster. Its\n"
    "                          address is then where atlas cluster said the\n"
    "                          masters are.\n"
    "   --leave                Forget which instance of the cluster it belongs\n"
    "                          to, so that it can join another, and stop. See\n"
    "                          docs/recovery.md.\n"
    "   --help, -h             Show this help.\n"
    "\n"
    "EXAMPLES:\n"
    "   atlas master --create-config m1 --new-cluster\n"
    "   atlas master m1\n";

static const char worker_help[] =
    "DESCRIPTION:\n"
    "   Runs a worker, which runs the containers of the tasks on this machine,\n"
    "   with the settings in FOLDER/config.json. With --create-config, makes such\n"
    "   a folder of the current cluster instead, to copy to a server. Its\n"
    "   config.json lists every setting, such as the CPUs, memory and volumes it\n"
    "   offers, with those that keep their default commented out.\n"
    "\n"
    "USAGE:\n"
    "   atlas worker [FOLDER]\n"
    "   atlas worker FOLDER --leave\n"
    "   atlas worker --create-config NAME\n"
    "\n"
    "OPTIONS:\n"
    "   --create-config NAME   Make the folder NAME.\n"
    "   --leave                Forget which instance of the cluster it belongs\n"
    "                          to, so that it can join another, and stop. See\n"
    "                          docs/recovery.md.\n"
    "   --help, -h             Show this help.\n"
    "\n"
    "EXAMPLES:\n"
    "   atlas worker --create-config node-1\n"
    "   atlas worker node-1\n";

static const char supervisor_help[] =
    "DESCRIPTION:\n"
    "   Runs a supervisor, which keeps the services running that were deployed\n"
    "   with atlas deploy, with the settings in FOLDER/config.json. With\n"
    "   --create-config, makes such a folder of the current cluster instead, to\n"
    "   copy to a server. Its config.json lists every setting, with those that\n"
    "   keep their default commented out.\n"
    "\n"
    "   With \"standby\": true, as --create-config writes it, one whose ID is in\n"
    "   use waits until the other is gone; without it, it takes over.\n"
    "\n"
    "USAGE:\n"
    "   atlas supervisor [FOLDER]\n"
    "   atlas supervisor FOLDER --leave\n"
    "   atlas supervisor --create-config ID\n"
    "\n"
    "OPTIONS:\n"
    "   --create-config ID     Make the folder ID, for the supervisor with that ID.\n"
    "   --leave                Forget which instance of the cluster it accepted.\n"
    "   --help, -h             Show this help.\n"
    "\n"
    "EXAMPLES:\n"
    "   atlas supervisor --create-config services\n"
    "   atlas supervisor services\n";

static const char manager_help[] =
    "DESCRIPTION:\n"
    "   Makes a folder for a manager of your own: a program, in any language, that\n"
    "   decides what runs, through a master's API. Its config.json says the\n"
    "   manager's ID, the folder with its certificate, and the master it reaches,\n"
    "   127.0.0.1:7401 until you change it. The manager reads it itself, and is\n"
    "   started however its operator likes: see docs/managers.md.\n"
    "\n"
    "USAGE:\n"
    "   atlas manager --create-config NAME\n"
    "\n"
    "OPTIONS:\n" HELP_LINE
    "\n"
    "EXAMPLES:\n"
    "   atlas manager --create-config batch\n";

static const char dev_help[] =
    "DESCRIPTION:\n"
    "   Runs a master, a worker and a supervisor on this machine, to try Atlas,\n"
    "   without certificates. The state is kept in atlas.journal, and the\n"
    "   worker's settings in the folder atlas-dev-worker, both in the current\n"
    "   directory.\n"
    "\n"
    "USAGE:\n"
    "   atlas dev [--volume NAME=PATH]...\n"
    "\n"
    "OPTIONS:\n"
    "   --volume NAME=PATH   Offer a file or directory of this machine by that\n"
    "                        name; may be repeated.\n"
    "   --help, -h           Show this help.\n"
    "\n"
    "EXAMPLES:\n"
    "   atlas dev\n"
    "   atlas dev --volume data=/srv/data\n";

/* Each command, and its help. */
static const struct {
    const char *command, *text;
} all[] = {
    { "init",       init_help       },
    { "cluster",    cluster_help    },
    { "admin",      admin_help      },
    { "deploy",     deploy_help     },
    { "status",     status_help     },
    { "services",   services_help   },
    { "logs",       logs_help       },
    { "execute",    execute_help    },
    { "stop",       stop_help       },
    { "tasks",      tasks_help      },
    { "pool",       pool_help       },
    { "nodes",      nodes_help      },
    { "masters",    masters_help    },
    { "managers",   managers_help   },
    { "remove",     remove_help     },
    { "cert",       cert_help       },
    { "account",    account_help    },
    { "accounts",   accounts_help   },
    { "upgrade",    upgrade_help    },
    { "recover",    recover_help    },
    { "version",    version_help    },
    { "master",     master_help     },
    { "worker",     worker_help     },
    { "supervisor", supervisor_help },
    { "manager",    manager_help    },
    { "dev",        dev_help        },
};

/**
 * Checks whether help is asked for, anywhere after the command's name.
 * @param argc  number of arguments after the name
 * @param argv  the name, and the arguments
 * @return      nonzero if one of them is --help or -h
 */
int at_help_asked(int argc, char **argv) {
    for (int i = 1; i <= argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Prints the help of a command, or the overview of all of them.
 * @param command  the command, or NULL for the overview
 * @return         0, or -1 if there is no such command
 */
int at_help_print(const char *command) {
    if (!command) {
        fputs(overview, stdout);
        return 0;
    }

    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (strcmp(all[i].command, command) == 0) {
            fputs(all[i].text, stdout);
            return 0;
        }
    }
    return -1;
}
