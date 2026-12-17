/* atlas admin --create: makes the identity of an admin of the current cluster,
 * with its CA, on the computer that has it. See docs/setup.md. */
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
 * Reads the arguments: --create, and the admin's name. Exits if they are not
 * right.
 * @param argc  number of arguments after "admin"
 * @param argv  "admin", and the arguments
 * @return      the admin's name
 */
static const char *parse(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "--create") != 0 || !at_id_valid(argv[2])) {
        at_misuse(HELP, "atlas admin --create takes the name of the admin, such as: atlas admin --create alice");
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
        printf("Give it to %s, who says once where the cluster is:\n"
               "  atlas cluster %s --master ADDRESS --tls %s\n",
               admin, cluster, dir);
        free(own);
        return;
    }

    at_settings_keep_identity(cluster, dir);
    printf("It is yours: the commands on this computer use it from now on.\n");
}

/**
 * Runs atlas admin --create.
 * @param argc  number of arguments after its name
 * @param argv  "admin", and the arguments
 * @return      the exit status
 */
int at_identity_command(int argc, char **argv) {
    const char *admin = parse(argc, argv);
    at_settings s     = { 0 };
    at_settings_read(&s);
    char       *ca      = at_settings_ca(&s, HELP);
    const char *cluster = at_settings_current(&s)->name;

    char dir[2 * AT_ID_MAX + 2];
    snprintf(dir, sizeof dir, "%s-%s", admin, cluster);
    make(ca, dir, admin);
    keep_own(cluster, dir, admin);

    free(ca);
    at_settings_free(&s);
    return 0;
}
