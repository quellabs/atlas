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
 * Takes the current cluster from the settings: where its masters are, the
 * certificates, and which instance of it the commands know.
 */
static void use_current(void) {
    if (!known->nmasters) {
        at_misuse(AT_HELP, "where are the masters of %s? First: atlas cluster %s --master ADDRESS", known->name, known->name);
    }
    nmasters = known->nmasters;
    memcpy(masters, known->masters, sizeof masters);
    tls_dir = at_settings_identity(known->name); /* stays for good */

    /* Only a master of our instance is believed about where the others are,
     * as workers do it. */
    instance_file = at_settings_instance_file(known->name);
    leave_how     = at_xcalloc(1, 2 * AT_ID_MAX);
    snprintf(leave_how, 2 * AT_ID_MAX, "atlas cluster %s --leave", known->name);
}

/**
 * Finds out which cluster to use: the current one. Without one, the master on
 * this machine, as atlas dev starts it.
 */
void at_current_choose(void) {
    if (at_settings_read(&settings) && (known = at_settings_current(&settings)) != NULL) {
        use_current();
        return;
    }
    masters[0] = "127.0.0.1:7400";
    nmasters   = 1;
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
 * Reads the key files that are passwords of logins: only what sends the
 * logins needs them.
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if all could be read
 */
int at_current_read_keys(char *error, size_t size) {
    return at_settings_read_keys(&settings, error, size);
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
