/* atlas init: makes the CA of a cluster and the identity of an admin, on the
 * admin's own computer, and remembers where they are. See docs/setup.md. */
#include "cli/commands/init.h"

#include "atlas/msg.h"
#include "atlas/tls.h"
#include "cli/files.h"
#include "cli/settings.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HELP "atlas --help"

/**
 * Makes the CA of a cluster, unless it is there. Exits if what is there is not
 * the CA of that cluster.
 * @param dir      its folder
 * @param cluster  the name of the cluster
 */
static void make_ca(const char *dir, const char *cluster) {
    char error[2048];
    if (at_path_exists(dir)) {
        char name[AT_ID_MAX + 1];
        if (!at_cert_ca_cluster(dir, name, sizeof name) || strcmp(name, cluster) != 0) {
            at_die("%s is here already, and is not the CA of the cluster %s", dir, cluster);
        }
        return;
    }

    if (!at_cert_create_ca(dir, cluster, error, sizeof error)) {
        at_die("%s", error);
    }
    printf("Made %s, the CA of the cluster %s. Keep it on this computer, and safe: whoever\n"
           "has it can do anything in the cluster.\n",
           dir, cluster);
}

/**
 * Makes the identity of an admin, unless it is there.
 * @param ca     the CA's folder
 * @param dir    the folder to make
 * @param admin  the admin's name
 */
static void make_admin(const char *ca, const char *dir, const char *admin) {
    char error[2048];
    if (at_path_exists(dir)) {
        printf("%s is here already; it is left as it is.\n", dir);
        return;
    }
    if (!at_cert_issue(ca, "admin", admin, dir, AT_CERT_DAYS, error, sizeof error)) {
        at_die("%s", error);
    }
    printf("Made %s, the identity of %s.\n", dir, admin);
}

/**
 * Remembers where the CA is. Keeps a copy of the identity if this person has
 * none in that cluster yet: that of another admin is made to be given away.
 * The CA's key is never copied: it would be one more place to steal it from.
 * @param cluster  the name of the cluster
 * @param ca       the CA's folder
 * @param admin    the identity's folder
 */
static void remember(const char *cluster, const char *ca, const char *admin) {
    at_settings s = { 0 };
    at_settings_read(&s);
    at_known_cluster *k       = at_settings_add(&s, cluster);
    char             *ca_path = at_path_resolve(ca);
    k->ca                     = ca_path;

    char *own = at_settings_identity(cluster);
    if (!own) {
        at_settings_keep_identity(cluster, admin);
    }
    char *path = at_settings_path("config.json");
    if (!at_settings_write(&s)) {
        at_die("cannot write %s", path);
    }

    printf("\n%s remembers the cluster %s, and %s. Next, say where its first master will\n"
           "be:\n"
           "  atlas cluster %s --master ADDRESS\n",
           path, cluster, own ? "its CA" : "your identity and its CA", cluster);
    free(path);
    free(own);
    free(ca_path);
    at_settings_free(&s);
}

/**
 * Reads the arguments: the name of the cluster, and the admin's as --admin.
 * Exits if they are not right.
 * @param argc     number of arguments after "init"
 * @param argv     "init", and the arguments
 * @param cluster  set to the name of the cluster
 * @param admin    set to the admin's name
 */
static void parse(int argc, char **argv, const char **cluster, const char **admin) {
    static const char usage[] = "atlas init takes the name of the cluster, and yours as --admin, such as: atlas init prod --admin alice";
    *cluster = *admin = NULL;

    for (int i = 1; i <= argc; i++) {
        if (i < argc && strcmp(argv[i], "--admin") == 0 && !*admin) {
            *admin = argv[++i];
            continue;
        }
        if (argv[i][0] == '-' || *cluster) {
            at_misuse(HELP, "%s", usage);
        }
        *cluster = argv[i];
    }

    if (!*cluster || !*admin || !at_id_valid(*cluster) || !at_id_valid(*admin)) {
        at_misuse(HELP, "%s", usage);
    }
}

/**
 * Runs atlas init.
 * @param argc  number of arguments after its name
 * @param argv  "init", and the arguments
 * @return      the exit status
 */
int at_init_command(int argc, char **argv) {
    const char *cluster, *admin;
    char        ca[AT_ID_MAX + 8], dir[2 * AT_ID_MAX + 2];
    parse(argc, argv, &cluster, &admin);

    snprintf(ca, sizeof ca, "ca-%s", cluster);
    snprintf(dir, sizeof dir, "%s-%s", admin, cluster);
    make_ca(ca, cluster);
    make_admin(ca, dir, admin);
    remember(cluster, ca, dir);
    return 0;
}
