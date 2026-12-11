#include "cli/cert.h"

#include "atlas/tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DAYS 7000 /* the CA itself lasts 7300 */

/**
 * Explains the commands.
 *
 * @return  the exit status
 */
static int usage(void) {
    fprintf(stderr,
            "usage: atlas cert create CA_DIR\n"
            "       atlas cert issue CA_DIR ROLE ID DIR [DAYS]\n"
            "       atlas cert block ID, and so on: see atlas --help\n"
            "The first makes a certificate authority for a cluster. Keep CA_DIR to yourself:\n"
            "whoever has it can do anything in the cluster.\n"
            "The second makes a certificate, valid for DAYS (default %d). ROLE is master,\n"
            "worker, manager or admin. ID is the worker's --name or the manager's --id, and\n"
            "for the others any name. DIR is what that program takes as --tls.\n",
            AT_CERT_DAYS);
    return 2;
}

/**
 * Runs a command.
 *
 * @param argc  number of arguments
 * @param argv  the arguments, from "create" or "issue" on
 * @return      the exit status
 */
int at_cert_command(int argc, char **argv) {
    char error[2048] = "";
    int  ok;
    if (argc == 2 && strcmp(argv[0], "create") == 0) {
        ok = at_cert_create_ca(argv[1], error, sizeof error);
    } else if ((argc == 5 || argc == 6) && strcmp(argv[0], "issue") == 0) {
        int days = argc == 6 ? atoi(argv[5]) : AT_CERT_DAYS;
        if (days < 1 || days > MAX_DAYS) {
            return usage();
        }
        ok = at_cert_issue(argv[1], argv[2], argv[3], argv[4], days, error, sizeof error);
    } else {
        return usage();
    }

    if (!ok) {
        fprintf(stderr, "%s\n", error);
    }
    return ok ? 0 : 1;
}
