/* atlas init: makes the CA of a cluster, on the admin's own computer, and
 * remembers where it is. See docs/setup.md. */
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
 * Remembers where the CA is. Its key is never copied: it would be one more
 * place to steal it from.
 * @param cluster  the name of the cluster
 * @param ca       the CA's folder
 */
static void remember(const char *cluster, const char *ca) {
    at_settings s = { 0 };
    at_settings_read(&s);
    at_known_cluster *k       = at_settings_add(&s, cluster);
    char             *ca_path = at_path_resolve(ca);
    k->ca                     = ca_path;

    char *path = at_settings_path("config.json");
    if (!at_settings_write(&s)) {
        at_die("cannot write %s", path);
    }
    printf("\n%s remembers the cluster %s, and its CA. Next, say where its first master\n"
           "will be, and make your identity:\n"
           "  atlas cluster %s --master ADDRESS\n"
           "  atlas admin --create YOUR-NAME\n",
           path, cluster, cluster);

    free(path);
    free(ca_path);
    at_settings_free(&s);
}

/**
 * Reads the arguments: the name of the cluster. Exits if it is not right.
 * @param argc  number of arguments after "init"
 * @param argv  "init", and the arguments
 * @return      the name of the cluster
 */
static const char *parse(int argc, char **argv) {
    if (argc != 1 || !at_id_valid(argv[1])) {
        at_misuse(HELP, "atlas init takes the name of the cluster, such as: atlas init prod");
    }
    return argv[1];
}

/**
 * Runs atlas init.
 * @param argc  number of arguments after its name
 * @param argv  "init", and the arguments
 * @return      the exit status
 */
int at_init_command(int argc, char **argv) {
    const char *cluster = parse(argc, argv);
    char        ca[AT_ID_MAX + 8];

    snprintf(ca, sizeof ca, "ca-%s", cluster);
    make_ca(ca, cluster);
    remember(cluster, ca);
    return 0;
}
