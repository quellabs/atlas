#include "cli/create.h"

#include "atlas/msg.h"
#include "atlas/tls.h"
#include "cli/files.h"
#include "cli/settings.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* What to make. */
typedef struct {
    const char *part, *name;
    char        help[64];
    const char *host;                     /* a master: where others reach it, as it was given */
    char        address[AT_ADDR_MAX + 1]; /* the same, with a port */
    const char *ca, *cluster;
    at_settings from; /* with the masters, for the others */
} job;

/**
 * Returns the command that starts a part.
 *
 * @param part  the part
 * @return      the command, without "atlas"
 */
static const char *command_of(const char *part) {
    return strcmp(part, "supervisor") == 0 ? "manager supervisor" : part;
}

/**
 * Checks whether it is for a certain part.
 *
 * @param j     the job
 * @param part  the part
 * @return      nonzero if it is
 */
static int is(const job *j, const char *part) {
    return strcmp(j->part, part) == 0;
}

/* ---- what is asked ---- */

/**
 * Reads an option. Exits if it is not valid.
 *
 * @param j      the job
 * @param name   the option
 * @param value  its value, or NULL
 */
static void read_option(job *j, const char *name, const char *value) {
    static const char *const known[] = { "--ca", "--cluster", "--master", NULL };
    if (value && strcmp(name, "--ca") == 0) {
        j->ca = value;
    } else if (value && strcmp(name, "--cluster") == 0) {
        j->cluster = value;
    } else if (value && strcmp(name, "--master") == 0 && j->from.nmasters < AT_MAX_MASTERS) {
        j->from.masters[j->from.nmasters++] = value;
    } else {
        at_bad_option(j->help, known, name, value);
    }
}

/**
 * Finds out where a new master can be reached. Exits if that was not said.
 *
 * @param j  the job
 */
static void find_address(job *j) {
    if (!j->host) {
        at_misuse(j->help, "where will others reach this master? For instance: atlas master --create-config %s 10.0.0.1", j->name);
    }
    const char *port = strrchr(j->host, ':');
    int         has  = port && !strchr(port, ']');
    if (snprintf(j->address, sizeof j->address, "%s%s", j->host, has ? "" : ":7400") >= (int)sizeof j->address) {
        at_misuse(j->help, "\"%s\" is too long for an address", j->host);
    }
}

/**
 * Finds out where the masters are. Exits if that is not known.
 *
 * @param j  the job
 */
static void find_masters(job *j) {
    if (j->from.nmasters) {
        return;
    }
    if (!at_settings_read(&j->from)) {
        at_misuse(j->help, "where are the masters? Use atlas connect first, or --master ADDRESS");
    }
    if (!j->cluster) {
        j->cluster = j->from.cluster;
    }
}

/**
 * Reads the arguments. Exits if they are not valid.
 *
 * @param j     set to the job
 * @param part  the part to make it for
 * @param argc  number of arguments, at least 1
 * @param argv  "--create-config", and the arguments
 */
static void read_args(job *j, const char *part, int argc, char **argv) {
    memset(j, 0, sizeof *j);
    j->part = part;
    j->ca   = "ca";
    snprintf(j->help, sizeof j->help, "atlas %s --help", command_of(part));

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            read_option(j, argv[i], argv[i + 1]);
            i++;
        } else if (!j->name) {
            j->name = argv[i];
        } else if (is(j, "master") && !j->host) {
            j->host = argv[i];
        } else {
            at_misuse(j->help, "\"%s\" does not belong here", argv[i]);
        }
    }

    if (!j->name || !at_id_valid(j->name)) {
        at_misuse(j->help, "it needs a name, of small letters, digits, dots and dashes, such as: atlas %s --create-config %s", command_of(part), is(j, "worker") ? "node-1" : is(j, "master") ? "m1 10.0.0.1"
                                                                                                                                                                                              : "services");
    }
    if (is(j, "master")) {
        find_address(j);
    } else {
        find_masters(j);
    }
}

/* ---- the folder ---- */

/**
 * Makes the folder, with a certificate in it. Exits if it cannot.
 *
 * @param j  the job
 */
static void make_certificate(const job *j) {
    char error[2048], *key = at_path_join(j->ca, "ca-key.pem");
    if (!at_path_exists(key)) {
        fprintf(stderr, "There is no %s, which is what makes certificates.\n", key);
        fprintf(stderr, "  If your cluster has it somewhere else: --ca FOLDER\n");
        fprintf(stderr, "  If this is a new cluster, make it first: atlas cert create %s\n", j->ca);
        exit(1);
    }
    if (at_path_exists(j->name)) {
        fprintf(stderr, "There is a %s here already; it is left as it is.\n", j->name);
        exit(1);
    }

    if (!at_cert_issue(j->ca, is(j, "supervisor") ? "manager" : j->part, j->name, j->name, AT_CERT_DAYS, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        exit(1);
    }
    free(key);
}

/**
 * Writes a file in the folder. Exits if it cannot.
 *
 * @param j     the job
 * @param name  the file's name
 * @param text  what to write
 * @param mode  who can read it
 */
static void write_file(const job *j, const char *name, const char *text, int mode) {
    char *path = at_path_join(j->name, name);
    if (!at_replace_file(path, text, strlen(text), mode)) {
        at_die("cannot write %s", path);
    }
    free(path);
}

/**
 * Adds what only a master has.
 *
 * @param j     the job
 * @param doc   the JSON document
 * @param root  the settings
 */
static void add_master(const job *j, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    char listen[32];
    snprintf(listen, sizeof listen, "0.0.0.0%s", strrchr(j->address, ':'));
    yyjson_mut_obj_add_strcpy(doc, root, "listen", listen);
    yyjson_mut_obj_add_str(doc, root, "address", j->address);
    yyjson_mut_obj_add_str(doc, root, "journal", "atlas.journal");
}

/**
 * Writes the settings.
 *
 * @param j  the job
 */
static void write_settings(const job *j) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, is(j, "supervisor") ? "id" : "name", j->name);
    yyjson_mut_obj_add_str(doc, root, "tls", ".");
    if (j->cluster) {
        yyjson_mut_obj_add_str(doc, root, "cluster", j->cluster);
    }

    if (is(j, "master")) {
        add_master(j, doc, root);
    } else {
        yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "masters");
        for (size_t i = 0; i < j->from.nmasters; i++) {
            yyjson_mut_arr_add_str(doc, list, j->from.masters[i]);
        }
    }
    if (is(j, "worker")) {
        yyjson_mut_obj_add_obj(doc, root, "volumes"); /* to be filled in */
    }
    if (is(j, "supervisor")) {
        yyjson_mut_obj_add_bool(doc, root, "standby", 1);
    }

    char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, NULL);
    if (!text) {
        at_die("out of memory");
    }
    write_file(j, "config.json", text, AT_PRIVATE);
    free(text);
    yyjson_mut_doc_free(doc);
}

/**
 * Writes the file with which systemd can start it.
 *
 * @param j  the job
 */
static void write_unit(const job *j) {
    char        name[64], text[1024];
    const char *command = command_of(j->part);
    snprintf(name, sizeof name, "atlas-%s.service", j->part);

    /* systemd should never give up: a master may be away for long. */
    snprintf(text, sizeof text,
             "# Starts atlas %s whenever this server starts. Put the program in\n"
             "# /usr/local/bin and this folder in /etc/atlas/%s, and then:\n"
             "#   sudo systemctl enable --now /etc/atlas/%s/%s\n"
             "[Unit]\n"
             "Description=Atlas %s\n"
             "After=network-online.target docker.service\n"
             "Wants=network-online.target\n"
             "StartLimitIntervalSec=0\n"
             "\n"
             "[Service]\n"
             "ExecStart=/usr/local/bin/atlas %s /etc/atlas/%s\n"
             "Restart=always\n"
             "RestartSec=2\n"
             "\n"
             "[Install]\n"
             "WantedBy=multi-user.target\n",
             command, j->part, j->part, name, j->part, command, j->part);
    write_file(j, name, text, AT_PUBLIC);
}

/**
 * Says what to do with the folder.
 *
 * @param j  the job
 */
static void explain(const job *j) {
    printf("Made the folder %s. Nothing has been started yet.\n\n", j->name);
    printf("Copy it to %s, with the atlas program, and start it there:\n", is(j, "master") ? j->host : "the server");
    printf("  atlas %s %s\n", command_of(j->part), j->name);

    if (is(j, "master")) {
        printf("\nIs it the first master of a new cluster? Then add --init to that.\n");
        printf("If not, let it in afterwards, from here:\n");
        printf("  atlas masters add %s %s\n", j->name, j->address);
    } else if (is(j, "supervisor") && strcmp(j->name, "services") != 0) {
        printf("\nIts name is not \"services\", so deploy to it by name:\n");
        printf("  atlas deploy FILE %s\n", j->name);
    }
}

/**
 * Makes a folder with all that a part needs to run on some server.
 *
 * @param part  the part: "master", "worker" or "supervisor"
 * @param argc  number of arguments, at least 1
 * @param argv  "--create-config", and the arguments, with NULL at the end
 * @return      the exit status
 */
int at_create_command(const char *part, int argc, char **argv) {
    job j;
    read_args(&j, part, argc, argv);
    make_certificate(&j);
    write_settings(&j);
    write_unit(&j);
    explain(&j);
    at_settings_free(&j.from);
    return 0;
}
