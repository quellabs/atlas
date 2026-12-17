#include "cli/current.h"

#include "cli/commands/admin.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char       *masters[AT_MAX_MASTERS];
static size_t            nmasters;
static const char       *tls_dir;
static at_settings       settings;
static at_known_cluster *known;                     /* the settings tell which; or NULL */
static char             *instance_file, *leave_how; /* of that cluster */

/**
 * Adds addresses of masters.
 * @param list  the addresses, separated by commas
 */
void at_current_add_masters(const char *list) {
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
void at_current_set_tls(const char *dir) {
    tls_dir = dir;
}

/**
 * Takes the current cluster from the settings: where its masters are, the
 * certificates, and which instance of it the commands know.
 */
static void use_current(void) {
    if (!known->nmasters) {
        at_misuse(AT_HELP, "where are the masters of %s? First: atlas cluster %s --master ADDRESS", known->name, known->name);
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
    snprintf(leave_how, 2 * AT_ID_MAX, "atlas cluster %s --leave", known->name);
}

/**
 * Finds out which cluster to use: the current one, unless other masters were
 * named. What was remembered describes one cluster as a whole, so it does not
 * count then.
 */
void at_current_choose(void) {
    const char *env = getenv("ATLAS_MASTER");
    if (!tls_dir) {
        tls_dir = getenv("ATLAS_TLS");
    }
    if (!nmasters && env) {
        at_current_add_masters(env);
    }

    if (!nmasters && at_settings_read(&settings) && (known = at_settings_current(&settings)) != NULL) {
        use_current();
    }
    if (!nmasters) {
        at_current_add_masters("127.0.0.1:7400");
    }
}

/**
 * Tells where the masters are.
 * @param n  set to how many addresses there are
 * @return   the addresses
 */
const char *const *at_current_masters(size_t *n) {
    *n = nmasters;
    return masters;
}

/**
 * Tells where the certificates are.
 * @return  the folder, or NULL if there are none
 */
const char *at_current_tls_dir(void) {
    return tls_dir;
}

/**
 * Tells the settings of this computer, as far as they were read.
 * @return  the settings
 */
const at_settings *at_current_settings(void) {
    return &settings;
}

/**
 * Tells the file that says which instance of the cluster the commands know.
 * @return  its path, or NULL if masters were named
 */
char *at_current_instance_file(void) {
    return instance_file;
}

/**
 * Tells how to make the commands forget the instance, for when a master
 * refuses us because it leads another.
 * @return  the command, or NULL
 */
const char *at_current_leave_how(void) {
    return leave_how;
}

/**
 * Frees what was read about the cluster.
 */
void at_current_free(void) {
    at_settings_free(&settings);
    free(instance_file);
    free(leave_how);
}
