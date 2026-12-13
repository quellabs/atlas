#include "cli/commands/connect.h"

#include "atlas/tls.h"
#include "cli/commands/admin.h"
#include "core/util.h"
#include "net/instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char       *masters[AT_MAX_MASTERS];
static size_t            nmasters;
static const char       *tls_dir;
static at_settings       settings;
static at_known_cluster *known;                       /* the settings tell which; or NULL */
static char             *instance_file, *leave_how;   /* of that cluster */
static const char       *connect_addr, *connect_name; /* atlas connect */
static int               connect_leave;

/**
 * Adds addresses of masters.
 * @param list  the addresses, separated by commas
 */
void at_connect_add_masters(const char *list) {
    char *copy = at_xcalloc(1, strlen(list) + 1); /* stays for good */
    strcpy(copy, list);
    for (const char *addr = strtok(copy, ","); addr; addr = strtok(NULL, ",")) {
        if (nmasters == AT_MAX_MASTERS) {
            at_die("too many masters");
        }
        masters[nmasters++] = addr;
    }
}

/**
 * Says where the certificates are, as --tls does.
 * @param dir  the folder
 */
void at_connect_set_tls(const char *dir) {
    tls_dir = dir;
}

/**
 * Takes the current cluster from the settings: where its masters are, the
 * certificates, and which instance of it the commands know.
 */
static void use_current(void) {
    if (!known->nmasters) {
        at_misuse(AT_HELP, "where are the masters of %s? First: atlas connect ADDRESS %s", known->name, known->name);
    }
    nmasters = known->nmasters;
    memcpy(masters, known->masters, sizeof masters);
    if (!tls_dir) {
        tls_dir = at_settings_identity(known->name); /* stays for good */
    }

    /* Only a master of our instance is believed about where the others are,
     * as workers do it. */
    instance_file = at_settings_instance_file(known->name);
    leave_how     = at_xcalloc(1, 2 * AT_ID_MAX);
    snprintf(leave_how, 2 * AT_ID_MAX, "atlas connect %s --leave", known->name);
}

/**
 * Finds out which cluster to use: the current one, unless other masters were
 * named. What was remembered describes one cluster as a whole, so it does not
 * count then.
 */
void at_connect_choose(void) {
    const char *env = getenv("ATLAS_MASTER");
    if (!tls_dir) {
        tls_dir = getenv("ATLAS_TLS");
    }
    if (!nmasters && env) {
        at_connect_add_masters(env);
    }

    if (!nmasters && at_settings_read(&settings) && (known = at_settings_current(&settings)) != NULL) {
        use_current();
    }
    if (!nmasters) {
        at_connect_add_masters("127.0.0.1:7400");
    }
}

/**
 * Tells where the masters are.
 * @param n  set to how many addresses there are
 * @return   the addresses
 */
const char *const *at_connect_masters(size_t *n) {
    *n = nmasters;
    return masters;
}

/**
 * Tells where the certificates are.
 * @return  the folder, or NULL if there are none
 */
const char *at_connect_tls_dir(void) {
    return tls_dir;
}

/**
 * Tells the settings of this computer, as far as they were read.
 * @return  the settings
 */
const at_settings *at_connect_settings(void) {
    return &settings;
}

/**
 * Tells the file that says which instance of the cluster the commands know.
 * @return  its path, or NULL if masters were named
 */
char *at_connect_instance_file(void) {
    return instance_file;
}

/**
 * Tells how to make the commands forget the instance, for when a master
 * refuses us because it leads another.
 * @return  the command, or NULL
 */
const char *at_connect_leave_how(void) {
    return leave_how;
}

/**
 * Frees what was read about the cluster.
 */
void at_connect_free(void) {
    at_settings_free(&settings);
    free(instance_file);
    free(leave_how);
}

/**
 * Remembers where to find the masters of a cluster, with the certificates to
 * use, and makes it the current cluster. Nothing is sent: the commands that
 * need the cluster connect to it, and check it then.
 * @return  the exit status
 */
static int connect_to(void) {
    at_settings_read(&settings);
    if (tls_dir && *tls_dir) {
        char cluster[AT_ID_MAX + 1];
        if (!at_cert_ca_cluster(tls_dir, cluster, sizeof cluster) || strcmp(cluster, connect_name) != 0) {
            at_die("%s has no certificates of the cluster %s", tls_dir, connect_name);
        }
        at_settings_keep_identity(connect_name, tls_dir);
    }

    known             = at_settings_add(&settings, connect_name);
    known->masters[0] = connect_addr;
    known->nmasters   = 1;
    settings.current  = known->name;
    char *path        = at_settings_path("config.json");
    if (!at_settings_write(&settings)) {
        at_die("cannot write %s", path);
    }

    /* Say what the commands will use from now on. */
    char *own = at_settings_identity(known->name);
    printf("%s is now the current cluster. Commands look for its masters at %s first.\n", known->name, connect_addr);
    printf(own ? "They use your certificate in %s.\n" : "There is no certificate of yours for it, in %s: that works only on this machine.\n", own ? own : path);
    for (size_t i = 0; i < settings.nlogins; i++) {
        printf("The next atlas deploy logs the cluster in to %s.\n", settings.logins[i].registry);
    }
    free(own);
    free(path);
    return 0;
}

/**
 * Makes the commands forget which instance of a cluster they work on, so that
 * the next master that they reach may lead it, as after a new start. See
 * docs/recovery.md.
 * @param cluster  the cluster
 * @return         the exit status
 */
static int forget_instance(const char *cluster) {
    char  why[512];
    char *path = at_settings_instance_file(cluster);
    if (!at_instance_leave(path, why, sizeof why)) {
        at_die("%s", why);
    }

    printf("Commands no longer know which instance of %s it is. The next master that they reach\n"
           "may lead it.\n",
           cluster);
    free(path);
    return 0;
}

/**
 * Lists the clusters that this computer knows. The current one is marked with
 * a star.
 */
static void list_known(void) {
    if (!settings.nclusters) {
        printf("This computer knows no cluster. To make one: atlas init NAME YOUR-NAME\n");
    }

    for (size_t i = 0; i < settings.nclusters; i++) {
        const at_known_cluster *k       = &settings.clusters[i];
        int                     current = k == at_settings_current(&settings);
        printf("%s %-20s", current ? "*" : " ", k->name);
        for (size_t m = 0; m < k->nmasters; m++) {
            printf("%s%s", m ? ", " : " ", k->masters[m]);
        }
        printf("%s\n", k->nmasters ? "" : " where it is, is not known yet");
    }
}

/**
 * Lists the clusters that this computer knows, or makes one of those the
 * current cluster.
 * @return  the exit status
 */
static int connect_known(void) {
    at_settings_read(&settings);

    /* A cluster that was named becomes the current one. */
    if (connect_name) {
        known = at_settings_find(&settings, connect_name);
        if (!known) {
            at_die("this computer does not know the cluster %s; say where it is: atlas connect ADDRESS %s", connect_name, connect_name);
        }
        settings.current = known->name;
        if (!at_settings_write(&settings)) {
            at_die("cannot write the settings in your home directory");
        }
    }

    if (connect_leave) {
        return forget_instance(known->name);
    }
    list_known();
    return 0;
}

/**
 * Tells an address from the name of a cluster: an address ends in a port.
 * @param s  either
 * @return   nonzero if it is an address
 */
static int is_address(const char *s) {
    const char *colon = strrchr(s, ':');
    return colon && colon[1] && strspn(colon + 1, "0123456789") == strlen(colon + 1);
}

/**
 * Takes an argument that is not an option: an address, if it looks like one
 * and there is none yet; or else the name.
 * @param arg  the argument
 */
static void take_word(const char *arg) {
    if (is_address(arg) && !connect_addr) {
        connect_addr = arg;
        return;
    }
    if (!connect_name) {
        connect_name = arg;
        return;
    }
    at_misuse(AT_HELP, "\"%s\" does not belong here: atlas connect takes an address and the name of a cluster", arg);
}

/**
 * Reads the arguments of the connect command, and exits if they are not right.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
static void parse(int argc, char **argv) {
    static const char *const options[] = { "--tls", "--leave", NULL };
    for (int i = 1; i <= argc; i++) {
        const char *value = i < argc ? argv[i + 1] : NULL;
        if (strcmp(argv[i], "--leave") == 0) {
            connect_leave = 1;
            continue;
        }

        /* The only other option is --tls, which has a value. */
        if (argv[i][0] == '-') {
            if (!value || strcmp(argv[i], "--tls") != 0) {
                at_bad_option(AT_HELP, options, argv[i], value);
            }
            tls_dir = value;
            i++;
            continue;
        }
        take_word(argv[i]);
    }
}

/**
 * Runs "atlas connect". It only changes the settings on this computer.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the exit status
 */
int at_connect_command(int argc, char **argv) {
    parse(argc, argv);
    if (connect_name && !at_id_valid(connect_name)) {
        at_misuse(AT_HELP, "\"%s\" is neither the address of a master with its port, such as 10.0.0.1:7400, nor the name of a cluster", connect_name);
    }
    if (connect_addr && !connect_name) {
        at_misuse(AT_HELP, "which cluster is at %s? Say its name: atlas connect %s NAME", connect_addr, connect_addr);
    }
    if (connect_leave && (connect_addr || !connect_name)) {
        at_misuse(AT_HELP, "--leave is for a cluster that this computer knows: atlas connect NAME --leave");
    }

    return connect_addr ? connect_to() : connect_known();
}
