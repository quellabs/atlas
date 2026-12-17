#include "cli/commands/cluster.h"

#include "atlas/tls.h"
#include "cli/commands/admin.h"
#include "cli/settings.h"
#include "core/util.h"
#include "net/instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static at_settings       settings;
static at_known_cluster *known;
static const char       *tls_dir;                 /* --tls */
static const char       *given_addr, *given_name; /* --master, and the name */
static int               given_leave;             /* --leave */

/**
 * Says which certificate the commands use in the cluster that was named. One
 * that this computer has the CA of can make it.
 * @param path  the file with the settings
 */
static void say_certificate(const char *path) {
    char *own = at_settings_identity(known->name);
    if (own) {
        printf("They use your certificate in %s.\n", own);
    } else if (known->ca) {
        printf("You have no certificate for it yet. Make yours with its CA: atlas admin --create YOUR-NAME\n");
    } else {
        printf("There is no certificate of yours for it, in %s: that works only on this machine.\n", path);
    }
    free(own);
}

/**
 * Remembers where to find the masters of a cluster, with the certificates to
 * use, and makes it the current cluster. Nothing is sent: the commands that
 * need the cluster connect to it, and check it then.
 * @return  the exit status
 */
static int remember_where(void) {
    at_settings_read(&settings);
    if (tls_dir && *tls_dir) {
        char cluster[AT_ID_MAX + 1];
        if (!at_cert_ca_cluster(tls_dir, cluster, sizeof cluster) || strcmp(cluster, given_name) != 0) {
            at_die("%s has no certificates of the cluster %s", tls_dir, given_name);
        }
        at_settings_keep_identity(given_name, tls_dir);
    }

    known             = at_settings_add(&settings, given_name);
    known->masters[0] = given_addr;
    known->nmasters   = 1;
    settings.current  = known->name;
    char *path        = at_settings_path("config.json");
    if (!at_settings_write(&settings)) {
        at_die("cannot write %s", path);
    }

    printf("%s is now the current cluster. Commands look for its masters at %s first.\n", known->name, given_addr);
    say_certificate(path);
    for (size_t i = 0; i < settings.nlogins; i++) {
        printf("The next atlas deploy logs the cluster in to %s.\n", settings.logins[i].registry);
    }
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
        printf("This computer knows no cluster. To make one: atlas init NAME\n");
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
static int use_known(void) {
    at_settings_read(&settings);

    /* A cluster that was named becomes the current one. */
    if (given_name) {
        known = at_settings_find(&settings, given_name);
        if (!known) {
            at_die("this computer does not know the cluster %s; say where it is: atlas cluster %s --master ADDRESS", given_name, given_name);
        }
        settings.current = known->name;
        if (!at_settings_write(&settings)) {
            at_die("cannot write the settings in your home directory");
        }
    }

    if (given_leave) {
        return forget_instance(known->name);
    }
    list_known();
    return 0;
}

/**
 * Takes an option that has a value: --master or --tls.
 * @param name   the option
 * @param value  its value, or NULL if there is none
 */
static void take_option(const char *name, const char *value) {
    static const char *const options[] = { "--master", "--tls", "--leave", NULL };
    if (!value) {
        at_bad_option(AT_HELP, options, name, value);
    }

    if (strcmp(name, "--master") == 0 && !given_addr) {
        given_addr = value;
        return;
    }
    if (strcmp(name, "--tls") == 0) {
        tls_dir = value;
        return;
    }
    at_bad_option(AT_HELP, options, name, value);
}

/**
 * Reads the arguments of atlas cluster, and exits if they are not right.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
static void parse(int argc, char **argv) {
    for (int i = 1; i <= argc; i++) {
        if (strcmp(argv[i], "--leave") == 0) {
            given_leave = 1;
            continue;
        }
        if (argv[i][0] == '-') {
            take_option(argv[i], i < argc ? argv[i + 1] : NULL);
            i++;
            continue;
        }

        /* The one word is the name of the cluster. */
        if (given_name) {
            at_misuse(AT_HELP, "\"%s\" does not belong here: atlas cluster takes the name of a cluster, and its master as --master", argv[i]);
        }
        given_name = argv[i];
    }
}

/**
 * Runs "atlas cluster". It only changes the settings on this computer.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the exit status
 */
int at_cluster_command(int argc, char **argv) {
    parse(argc, argv);
    if (given_name && !at_id_valid(given_name)) {
        at_misuse(AT_HELP, "\"%s\" is not the name of a cluster; its master goes with --master", given_name);
    }
    if (given_addr && !at_addr_valid(given_addr)) {
        at_misuse(AT_HELP, "--master is the address of a master with its port, such as 10.0.0.1:7400");
    }

    /* An address goes with a cluster, and --leave with one that is known. */
    if (given_addr && !given_name) {
        at_misuse(AT_HELP, "which cluster is at %s? Say its name: atlas cluster NAME --master %s", given_addr, given_addr);
    }
    if (given_leave && (given_addr || !given_name)) {
        at_misuse(AT_HELP, "--leave is for a cluster that this computer knows: atlas cluster NAME --leave");
    }

    return given_addr ? remember_where() : use_known();
}
