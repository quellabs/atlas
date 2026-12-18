/* atlas admin: an admin's identity in the current cluster. --create makes one
 * with the cluster's CA, on the computer that has it; --use takes one that was
 * made elsewhere, as this person's own. See docs/setup.md. */
#include "cli/commands/identity.h"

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
 * Reads the arguments: --create and the admin's name, or --use and a folder.
 * Exits if they are not right.
 * @param argc    number of arguments after "admin"
 * @param argv    "admin", and the arguments
 * @param create  set to nonzero for --create
 * @return        the admin's name, or the folder
 */
static const char *parse(int argc, char **argv, int *create) {
    static const char usage[] = "atlas admin makes an identity, or takes yours: atlas admin --create NAME, or atlas admin --use DIR";
    if (argc != 2) {
        at_misuse(HELP, "%s", usage);
    }

    *create = strcmp(argv[1], "--create") == 0;
    if (!*create && strcmp(argv[1], "--use") != 0) {
        at_misuse(HELP, "%s", usage);
    }
    if (*create && !at_id_valid(argv[2])) {
        at_misuse(HELP, "the name of an admin is of small letters, digits, dots and dashes, such as: atlas admin --create alice");
    }
    return argv[2];
}

/**
 * Makes the identity. Exits if the folder is there already, or if it cannot.
 * @param ca     the CA's folder
 * @param dir    the folder to make
 * @param admin  the admin's name
 */
static void make(const char *ca, const char *dir, const char *admin) {
    char error[2048];
    if (at_path_exists(dir)) {
        at_die("%s is here already; it is left as it is", dir);
    }
    if (!at_cert_issue(ca, "admin", admin, dir, AT_CERT_DAYS, error, sizeof error)) {
        at_die("%s", error);
    }
    printf("Made %s, the identity of %s.\n", dir, admin);
}

/**
 * Keeps a copy of the identity as this person's own, if they have none in the
 * cluster yet. Another is made to be given away.
 * @param cluster  the cluster
 * @param dir      the identity's folder
 * @param admin    the admin's name
 */
static void keep_own(const char *cluster, const char *dir, const char *admin) {
    char *own = at_settings_identity(cluster);
    if (own) {
        printf("Give it to %s, who says where the cluster is, and uses it:\n"
               "  atlas cluster %s --master ADDRESS\n"
               "  atlas admin --use %s\n",
               admin, cluster, dir);
        free(own);
        return;
    }

    at_settings_keep_identity(cluster, dir);
    printf("It is yours: the commands on this computer use it from now on.\n");
}

/**
 * Makes the identity of an admin with the CA of the current cluster.
 * @param s      the settings, which have been read
 * @param admin  the admin's name
 */
static void create(at_settings *s, const char *admin) {
    char       *ca      = at_settings_ca(s, HELP);
    const char *cluster = at_settings_current(s)->name;
    char        dir[2 * AT_ID_MAX + 2];

    snprintf(dir, sizeof dir, "%s-%s", admin, cluster);
    make(ca, dir, admin);
    keep_own(cluster, dir, admin);
    free(ca);
}

/**
 * Takes an identity that was made elsewhere as this person's own in the
 * current cluster, in place of the one they had. Exits if it is not of that
 * cluster.
 * @param s    the settings, which have been read
 * @param dir  the identity's folder
 */
static void use(at_settings *s, const char *dir) {
    const at_known_cluster *k = at_settings_current(s);
    char                    cluster[AT_ID_MAX + 1];
    if (!k) {
        at_misuse(HELP, "which cluster? First: atlas cluster NAME --master ADDRESS");
    }
    if (!at_cert_ca_cluster(dir, cluster, sizeof cluster) || strcmp(cluster, k->name) != 0) {
        at_die("%s has no certificates of the cluster %s", dir, k->name);
    }

    at_settings_keep_identity(k->name, dir);
    printf("The commands on this computer use the certificate in %s for %s from now on.\n", dir, k->name);
}

/**
 * Runs atlas admin.
 * @param argc  number of arguments after its name
 * @param argv  "admin", and the arguments
 * @return      the exit status
 */
int at_identity_command(int argc, char **argv) {
    int         creating;
    const char *given = parse(argc, argv, &creating);
    at_settings s     = { 0 };
    at_settings_read(&s);

    if (creating) {
        create(&s, given);
    } else {
        use(&s, given);
    }
    at_settings_free(&s);
    return 0;
}
