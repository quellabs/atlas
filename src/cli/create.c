#include "cli/create.h"

#include "atlas/msg.h"
#include "atlas/net.h"
#include "atlas/tls.h"
#include "cli/config.h"
#include "cli/files.h"
#include "cli/settings.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

/* What to make. */
typedef struct {
    const char       *part, *name;
    char              help[64];
    const char       *host;                     /* names: where it is asked; a master: where others reach it */
    char              address[AT_ADDR_MAX + 1]; /* a master: the same, with a port */
    int               new_cluster;              /* a master that starts the cluster */
    const char       *api, *api_advertise;      /* a master: for managers, if they were given */
    char             *ca;                       /* the CA's folder */
    const char       *dns, *forward;            /* addresses, separated by commas; or NULL */
    const char       *master;                   /* the supervisor and names: a master's API, or NULL */
    at_settings       from;                     /* what this computer remembers */
    at_known_cluster *cluster;                  /* the current one, of which it is */
    char            **program;                  /* a manager of your own: what to start, or NULL */
} job;

/**
 * Checks whether it is for a certain part.
 * @param j     the job
 * @param part  the part
 * @return      nonzero if it is
 */
static int is(const job *j, const char *part) {
    return strcmp(j->part, part) == 0;
}

/**
 * Checks whether it is for a manager, the supervisor or another.
 * @param j  the job
 * @return   nonzero if it is
 */
static int is_manager(const job *j) {
    return is(j, "supervisor") || is(j, "names") || is(j, "manager");
}

/**
 * Returns what the part is called on the server: a manager of your own has a
 * name, as there may be several.
 * @param j  the job
 * @return   the name
 */
static const char *name_there(const job *j) {
    return is(j, "manager") ? j->name : j->part;
}

/* ---- what is asked ---- */

/**
 * Reads an option that only a master has.
 * @param j      the job
 * @param name   the option
 * @param value  what follows it
 * @return       nonzero if it was one
 */
static int read_master_option(job *j, const char *name, const char *value) {
    if (strcmp(name, "--address") == 0) {
        j->host = value;
        return 1;
    }

    /* Where it listens for managers, and where they reach it. */
    if (strcmp(name, "--api") == 0) {
        j->api = value;
        return 1;
    }
    if (strcmp(name, "--api-advertise") == 0) {
        j->api_advertise = value;
        return 1;
    }
    return 0;
}

/**
 * Reads where the supervisor or names reaches a master's API. Exits if that
 * is not an address.
 * @param j      the job
 * @param value  the address
 */
static void read_api(job *j, const char *value) {
    struct sockaddr_storage sa;
    if (at_addr_parse(value, &sa) != AT_OK) {
        at_misuse(j->help, "--master is the address of a master's API, such as 10.0.0.1:7401");
    }
    j->master = value;
}

/**
 * Reads an option. Exits if it is not valid.
 * @param j      the job
 * @param name   the option
 * @param value  what follows it, or NULL
 * @return       1 if it took that as its value, else 0
 */
static int read_option(job *j, const char *name, const char *value) {
    static const char *const known[] = { "--new-cluster", "--address", "--api", "--api-advertise", "--dns", "--forward", "--master", NULL };
    if (is(j, "master") && strcmp(name, "--new-cluster") == 0) {
        j->new_cluster = 1;
        return 0;
    }

    if (value && is(j, "master") && read_master_option(j, name, value)) {
        return 1;
    }
    if (value && strcmp(name, "--master") == 0 && (is(j, "supervisor") || is(j, "names"))) {
        read_api(j, value);
        return 1;
    }

    if (value && strcmp(name, "--dns") == 0 && is(j, "worker")) {
        j->dns = value;
    } else if (value && strcmp(name, "--forward") == 0 && is(j, "names")) {
        j->forward = value;
    } else {
        at_bad_option(j->help, known, name, value);
    }
    return 1;
}

/**
 * Finds out where a new master can be reached. The one that starts the cluster
 * is where atlas connect was told it would be; one that joins is where it
 * connects from, unless --address says otherwise. Exits if that is not known.
 * @param j  the job
 */
static void find_address(job *j) {
    if (!j->host && j->new_cluster && j->cluster->nmasters == 1) {
        j->host = j->cluster->masters[0];
    }
    if (!j->host && !j->new_cluster) {
        snprintf(j->address, sizeof j->address, ":7400");
        return;
    }
    if (!j->host) {
        at_misuse(j->help, "where will others reach this master? Say it with --address, such as: atlas master --create-config %s --new-cluster --address 10.0.0.1", j->name);
    }

    const char *port = strrchr(j->host, ':');
    int         has  = port && !strchr(port, ']');
    if (snprintf(j->address, sizeof j->address, "%s%s", j->host, has ? "" : ":7400") >= (int)sizeof j->address) {
        at_misuse(j->help, "\"%s\" is too long for an address", j->host);
    }
}

/**
 * Checks where a new master listens for managers, and where it tells them to
 * reach it. Each is only what was given: neither comes from the other address,
 * and giving the second does not change the first. Exits if they do not go
 * together.
 * @param j  the job
 */
static void check_api(const job *j) {
    const char *listen = j->api ? j->api : AT_API_LISTEN;
    const char *why    = at_addr_advertised(listen, j->api_advertise);
    if (why) {
        at_misuse(j->help, "managers could not reach this master: %s. Say where it listens with --api, and where they reach it with --api-advertise, such as: --api 0.0.0.0:7401 --api-advertise 10.0.0.1:7401", why);
    }
}

/**
 * Finds the current cluster, with its CA and its masters. Exits if this
 * computer does not know them.
 * @param j  the job
 */
static void find_cluster(job *j) {
    at_settings_read(&j->from);
    j->ca      = at_settings_ca(&j->from, j->help);
    j->cluster = at_settings_current(&j->from);
    if (!j->cluster->nmasters && !j->new_cluster) {
        at_misuse(j->help, "where are the masters of %s? First: atlas connect ADDRESS %s", j->cluster->name, j->cluster->name);
    }
}

/**
 * Gives an example of a name, and of what else belongs with it.
 * @param j  what is being made
 * @return   the example
 */
static const char *example(const job *j) {
    static const char *const all[][2] = {
        { "master",  "m1"               },
        { "worker",  "node-1"           },
        { "names",   "names-1 10.0.0.1" },
        { "manager", "batch"            }
    };
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (is(j, all[i][0])) {
            return all[i][1];
        }
    }
    return "services";
}

/**
 * Reads the arguments. Exits if they are not valid.
 * @param j     set to the job
 * @param part  the part to make it for
 * @param argc  number of arguments, at least 1
 * @param argv  "--create-config", and the arguments
 */
static void read_args(job *j, const char *part, int argc, char **argv) {
    memset(j, 0, sizeof *j);
    j->part = part;
    snprintf(j->help, sizeof j->help, "atlas %s --help", at_part_command(part));

    for (int i = 1; i < argc; i++) {
        if (is(j, "manager") && strcmp(argv[i], "--") == 0) {
            j->program = argv + i + 1;
            break;
        }

        /* An option; or else the name, and for names the address after it. */
        if (argv[i][0] == '-') {
            i += read_option(j, argv[i], argv[i + 1]);
        } else if (!j->name) {
            j->name = argv[i];
        } else if (is(j, "names") && !j->host) {
            j->host = argv[i];
        } else {
            at_misuse(j->help, "\"%s\" does not belong here", argv[i]);
        }
    }

    if (!j->name || !at_id_valid(j->name)) {
        at_misuse(j->help, "it needs a name, of small letters, digits, dots and dashes, such as: atlas %s --create-config %s", at_part_command(part), example(j));
    }
    int taken = strcmp(j->name, "supervisor") == 0 || strcmp(j->name, "names") == 0 || strcmp(j->name, "master") == 0 || strcmp(j->name, "worker") == 0;
    if (is(j, "manager") && taken) {
        at_misuse(j->help, "a manager of your own cannot be called %s, as a part of Atlas is", j->name);
    }
    if (is(j, "names") && (!j->host || !j->forward)) {
        at_misuse(j->help, "at which address is it asked for names, and to which servers does it pass on other names? For instance: atlas manager names --create-config %s 10.0.0.1 --forward 1.1.1.1", j->name);
    }

    find_cluster(j);
    if (is(j, "master")) {
        find_address(j);
        check_api(j);
    }
}

/* ---- the folder ---- */

/**
 * Makes the folder, with a certificate in it. Exits if it cannot.
 * @param j  the job
 */
static void make_certificate(const job *j) {
    char error[2048];
    if (at_path_exists(j->name)) {
        fprintf(stderr, "There is a %s here already; it is left as it is.\n", j->name);
        exit(1);
    }
    if (!at_cert_issue(j->ca, is_manager(j) ? "manager" : j->part, j->name, j->name, AT_CERT_DAYS, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        exit(1);
    }
}

/**
 * Writes a file in the folder. Exits if it cannot.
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
 * @param j     the job
 * @param doc   the JSON document
 * @param root  the settings
 */
static void add_master(const job *j, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    char listen[32];
    snprintf(listen, sizeof listen, "0.0.0.0%s", strrchr(j->address, ':'));
    yyjson_mut_obj_add_strcpy(doc, root, "listen", listen);
    if (j->host) {
        yyjson_mut_obj_add_str(doc, root, "address", j->address);
    }

    /* Managers reach it only where it was told: see check_api. */
    if (j->api) {
        yyjson_mut_obj_add_str(doc, root, "api", j->api);
    }
    if (j->api_advertise) {
        yyjson_mut_obj_add_str(doc, root, "api_advertise", j->api_advertise);
    }
    yyjson_mut_obj_add_str(doc, root, "journal", "atlas.journal");
    if (j->new_cluster) {
        yyjson_mut_obj_add_bool(doc, root, "new_cluster", 1);
    }
}

/**
 * Adds a list to the settings.
 * @param doc   the JSON
 * @param root  the settings
 * @param key   its name
 * @param text  what is in it, separated by commas; or NULL for no list
 */
static void add_list(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *key, const char *text) {
    if (!text) {
        return;
    }
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, key);
    for (size_t len; *text; text += len + (text[len] == ',')) {
        len = strcspn(text, ",");
        yyjson_mut_arr_add_strncpy(doc, list, text, len);
    }
}

/**
 * Writes where the part connects to the masters. The supervisor and names use
 * one master's API, and only one that they were given: without it, they use
 * the one on their own machine. The others use the masters that this
 * computer knows.
 * @param j     the job
 * @param doc   the settings
 * @param root  their object
 */
static void add_masters(const job *j, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    if (is(j, "supervisor") || is(j, "names")) {
        if (j->master) {
            yyjson_mut_obj_add_str(doc, root, "master", j->master);
        }
        return;
    }

    yyjson_mut_val *list = j->cluster->nmasters ? yyjson_mut_obj_add_arr(doc, root, "masters") : NULL;
    for (size_t i = 0; i < j->cluster->nmasters; i++) {
        yyjson_mut_arr_add_str(doc, list, j->cluster->masters[i]);
    }
}

/**
 * Writes the settings.
 * @param j  the job
 */
static void write_settings(const job *j) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, is_manager(j) ? "id" : "name", j->name);
    yyjson_mut_obj_add_str(doc, root, "tls", ".");
    if (is(j, "master")) {
        add_master(j, doc, root);
    }

    add_masters(j, doc, root);

    if (is(j, "worker")) {
        yyjson_mut_obj_add_obj(doc, root, "volumes"); /* to be filled in */
        add_list(doc, root, "dns", j->dns);
    }
    if (is(j, "names")) {
        yyjson_mut_obj_add_str(doc, root, "listen", j->host);
        add_list(doc, root, "forward", j->forward);
    } else if (is_manager(j)) {
        yyjson_mut_obj_add_bool(doc, root, "standby", 1);
    }

    if (is(j, "manager")) {
        yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root, "program"); /* may be filled in later */
        for (char **arg = j->program; arg && *arg; arg++) {
            yyjson_mut_arr_add_str(doc, list, *arg);
        }
    }

    char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, NULL);
    if (!text) {
        at_die("out of memory");
    }
    write_file(j, "config.json", text, AT_PRIVATE);
    free(text);
    yyjson_mut_doc_free(doc);
}

/* The file with which systemd starts a part; write_unit fills it in. */
#define UNIT_FILE                                                         \
    "# Starts atlas %s whenever this server starts. Put the program in\n" \
    "# /usr/local/bin and this folder in /etc/atlas/%s, and then:\n"      \
    "#   sudo systemctl enable --now /etc/atlas/%s/%s\n"                  \
    "[Unit]\n"                                                            \
    "Description=Atlas %s\n"                                              \
    "After=network-online.target docker.service\n"                        \
    "Wants=network-online.target\n"                                       \
    "StartLimitIntervalSec=0\n"                                           \
    "\n"                                                                  \
    "[Service]\n"                                                         \
    "ExecStart=/usr/local/bin/atlas %s /etc/atlas/%s\n"                   \
    "Restart=%s\n"                                                        \
    "RestartSec=2\n"                                                      \
    "\n"                                                                  \
    "[Install]\n"                                                         \
    "WantedBy=multi-user.target\n"

/**
 * Writes the file with which systemd can start it.
 * @param j  the job
 */
static void write_unit(const job *j) {
    char        name[AT_ID_MAX + 32], text[2048];
    const char *there   = name_there(j);
    const char *command = at_part_command(j->part);
    snprintf(name, sizeof name, "atlas-%s.service", there);

    /* systemd should never give up: a master may be away for long. But a
     * manager of your own may be done. */
    snprintf(text, sizeof text, UNIT_FILE, command, there, there, name, there, command, there, is(j, "manager") ? "on-failure" : "always");
    write_file(j, name, text, AT_PUBLIC);
}

/**
 * Says what to do with the folder.
 * @param j  the job
 */
static void explain(const job *j) {
    printf("Made the folder %s, of the cluster %s. Nothing has been started yet.\n\n", j->name, j->cluster->name);
    printf("Copy it to %s, with the atlas program, and start it there:\n", j->host ? j->host : "the server");
    printf("  atlas %s %s\n", at_part_command(j->part), j->name);

    /* What else to know, which depends on the part. */
    if (is(j, "master") && !j->new_cluster) {
        printf("\nIt asks the masters to let it join. atlas masters shows it once it is in, and\n");
        printf("that it has a vote once it has caught up.\n");
    }
    if (is(j, "names")) {
        printf("\nContainers use it if their worker's config.json says so: \"dns\": [\"%s\"]\n", j->host);
        printf("Run two of these, on different machines: without them, containers cannot look up any name.\n");
    }

    if (is(j, "manager") && !(j->program && *j->program)) {
        printf("\nFirst say which program it is, in its config.json: \"program\": [\"python\", \"batch.py\"]\n");
        printf("It is started in that folder, so it can be put there too.\n");
    }
    if (is(j, "supervisor") && strcmp(j->name, "services") != 0) {
        printf("\nIts name is not \"services\", so deploy to it by name:\n");
        printf("  atlas deploy FILE %s\n", j->name);
    }
}

/**
 * Makes a folder with all that a part needs to run on some server.
 * @param part  the part: "master", "worker", "supervisor" or "manager"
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

    free(j.ca);
    at_settings_free(&j.from);
    return 0;
}
