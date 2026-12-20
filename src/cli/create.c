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
    const char       *host;                     /* a master: where others reach it, if that is known */
    char              address[AT_ADDR_MAX + 1]; /* a master: the same, with a port */
    int               new_cluster;              /* a master that starts the cluster */
    char             *ca;                       /* the CA's folder */
    at_settings       from;                     /* what this computer remembers */
    at_known_cluster *cluster;                  /* the current one, of which it is */
    at_buf            text;                     /* of config.json, as it is written */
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
    return is(j, "supervisor") || is(j, "manager");
}

/* ---- what is asked ---- */

/**
 * Reads an option. Only a master has one, --new-cluster: it changes how the
 * folder is made. Exits if it is another.
 * @param j     the job
 * @param name  the option
 */
static void read_option(job *j, const char *name) {
    if (is(j, "master") && strcmp(name, "--new-cluster") == 0) {
        j->new_cluster = 1;
        return;
    }
    at_misuse(j->help, "there is no option %s: the settings are in the folder's config.json, to be changed there", name);
}

/**
 * Finds out where a new master can be reached. The one that starts the cluster
 * is where atlas cluster was told it would be, if it was told one master; one
 * that joins is where it connects from. Otherwise "address" is left for the
 * person to fill in, and the master listens on the usual port.
 * @param j  the job
 */
static void find_address(job *j) {
    if (!j->host && j->new_cluster && j->cluster->nmasters == 1) {
        j->host = j->cluster->masters[0];
    }
    if (!j->host) {
        snprintf(j->address, sizeof j->address, ":7400");
        return;
    }

    const char *port = strrchr(j->host, ':');
    int         has  = port && !strchr(port, ']');
    if (snprintf(j->address, sizeof j->address, "%s%s", j->host, has ? "" : ":7400") >= (int)sizeof j->address) {
        at_misuse(j->help, "\"%s\" is too long for an address", j->host);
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
        at_misuse(j->help, "where are the masters of %s? First: atlas cluster %s --master ADDRESS", j->cluster->name, j->cluster->name);
    }
}

/**
 * Gives an example of a name, and of what else belongs with it.
 * @param j  what is being made
 * @return   the example
 */
static const char *example(const job *j) {
    static const char *const all[][2] = {
        { "master",  "m1"     },
        { "worker",  "node-1" },
        { "manager", "batch"  }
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
    snprintf(j->help, sizeof j->help, "atlas %s --help", part);

    /* Options, and the name. */
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            read_option(j, argv[i]);
        } else if (!j->name) {
            j->name = argv[i];
        } else {
            at_misuse(j->help, "\"%s\" does not belong here", argv[i]);
        }
    }

    if (!j->name || !at_id_valid(j->name)) {
        at_misuse(j->help, "it needs a name, of small letters, digits, dots and dashes, such as: atlas %s --create-config %s", part, example(j));
    }
    int taken = strcmp(j->name, "supervisor") == 0 || strcmp(j->name, "master") == 0 || strcmp(j->name, "worker") == 0;
    if (is(j, "manager") && taken) {
        at_misuse(j->help, "a manager of your own cannot be called %s, as a part of Atlas is", j->name);
    }

    find_cluster(j);
    if (is(j, "master")) {
        find_address(j);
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
 * Gives a worker the certificate for lookups, in the folder lookup, which it
 * offers to containers as the volume atlas.lookup (docs/lookup.md). It has
 * the ID lookup in every worker, so that one block cuts all of them off.
 * Exits if it cannot.
 * @param j  the job
 */
static void make_lookup_certificate(const job *j) {
    char  error[2048];
    char *dir = at_path_join(j->name, "lookup");
    if (!at_cert_issue(j->ca, "lookup", "lookup", dir, AT_CERT_DAYS, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        exit(1);
    }
    free(dir);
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
 * Adds a line to config.json: a setting, or one that is commented out, which
 * shows its form and what it is for. Every line ends with a comma, which
 * Atlas accepts, so that any of them can be commented in.
 * @param j        the job
 * @param key      the setting
 * @param value    its value, as JSON
 * @param comment  what it is, for one that is commented out; or NULL
 */
static void add_line(job *j, const char *key, const char *value, const char *comment) {
    char line[4608], setting[4096];
    snprintf(setting, sizeof setting, "\"%s\": %s,", key, value);
    if (comment) {
        snprintf(line, sizeof line, "  // %-36s // %s\n", setting, comment);
    } else {
        snprintf(line, sizeof line, "  %s\n", setting);
    }
    at_buf_add(&j->text, line, strlen(line));
}

/**
 * Adds a setting that is text.
 * @param j      the job
 * @param key    the setting
 * @param value  its text, which needs no escaping: an ID, an address or a path
 */
static void add_text(job *j, const char *key, const char *value) {
    char quoted[512];
    snprintf(quoted, sizeof quoted, "\"%s\"", value);
    add_line(j, key, quoted, NULL);
}

/**
 * Adds the masters that this computer knows, which the part asks first.
 * @param j  the job
 */
static void add_masters(job *j) {
    char list[2048] = "[";
    if (!j->cluster->nmasters) {
        return;
    }
    for (size_t i = 0; i < j->cluster->nmasters; i++) {
        size_t len = strlen(list);
        snprintf(list + len, sizeof list - len, "%s\"%s\"", i ? ", " : "", j->cluster->masters[i]);
    }
    strncat(list, "]", sizeof list - strlen(list) - 1);
    add_line(j, "masters", list, NULL);
}

/**
 * Adds what a master has.
 * @param j  the job
 */
static void add_master(job *j) {
    char listen[32];
    snprintf(listen, sizeof listen, "0.0.0.0%s", strrchr(j->address, ':'));
    add_text(j, "listen", listen);
    if (j->host) {
        add_text(j, "address", j->address);
    }

    /* The first master starts the cluster; every other one asks it to join,
     * and learns the other masters from the journal. */
    add_text(j, "journal", "atlas.journal");
    if (j->new_cluster) {
        add_line(j, "new_cluster", "true", NULL);
    } else {
        add_text(j, "master", j->cluster->masters[0]);
    }
    at_buf_add(&j->text, "\n", 1);

    /* Without the address, a master that starts the cluster does not start. */
    if (!j->host && j->new_cluster) {
        add_line(j, "address", "\"10.0.0.1:7400\"", "needed: where others reach it");
    }
    add_line(j, "api", "\"0.0.0.0:7401\"", "where it listens for managers; default 127.0.0.1:7401");
    add_line(j, "api_advertise", "\"10.0.0.1:7401\"", "where managers reach it, if that is different");
    add_line(j, "web", "\"0.0.0.0:7402\"", "where it serves the web page; default 127.0.0.1:7402");
    add_line(j, "lost_after", "60", "seconds until a node that is away is lost");
    add_line(j, "compact", "\"4m\"", "compact the journal once it is larger than this");
}

/**
 * Adds what a worker has.
 * @param j  the job
 */
static void add_worker(job *j) {
    add_masters(j);

    at_buf_add(&j->text, "\n", 1);
    add_line(j, "cpu", "2", "the CPUs it offers; default all");
    add_line(j, "memory", "\"4g\"", "the memory it offers; default all");
    add_line(j, "volumes", "{ \"data\": \"/srv/data\" }", "files or directories it offers, by name");
    add_line(j, "attributes", "{ \"rack\": \"a\" }", "facts that services choose nodes by");

    add_line(j, "address", "\"10.0.0.5\"", "where other machines reach it; default where it reaches the master from");
    add_line(j, "dns", "[\"10.0.0.1\"]", "the DNS servers that containers ask; default Docker's");
    add_line(j, "keep", "600", "seconds to keep containers that ended, and their logs");
    add_line(j, "runtime", "\"docker\"", "the container system that runs the tasks; for now only Docker");
    add_line(j, "docker", "\"/var/run/docker.sock\"", "Docker's socket or named pipe");
}

/**
 * Adds what a supervisor has.
 * @param j  the job
 */
static void add_supervisor(job *j) {
    add_line(j, "standby", "true", NULL);

    at_buf_add(&j->text, "\n", 1);
    add_line(j, "master", "\"10.0.0.1:7401\"", "the API of a master; default 127.0.0.1:7401");
    add_line(j, "services", "\"services.json\"", "run the services in this file, instead of those deployed");
}

/**
 * Writes the settings of a manager of one's own. The manager reads them
 * itself, so they are plain JSON, without comments, with every setting.
 * @param j  the job
 */
static void write_own(const job *j) {
    yyjson_mut_doc *doc  = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "id", j->name);
    yyjson_mut_obj_add_str(doc, root, "tls", ".");
    yyjson_mut_obj_add_str(doc, root, "master", AT_API_LISTEN);

    char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END, NULL);
    if (!text) {
        at_die("out of memory");
    }
    write_file(j, "config.json", text, AT_PRIVATE);
    free(text);
    yyjson_mut_doc_free(doc);
}

/**
 * Writes the settings: those that the folder needs, and the others commented
 * out, with what they are for. Those keep their defaults, so that a default
 * that changes in a later version reaches the folder too.
 * @param j  the job
 */
static void write_settings(job *j) {
    if (is(j, "manager")) {
        write_own(j);
        return;
    }

    at_buf_add(&j->text, "{\n", 2);
    add_text(j, is(j, "supervisor") ? "id" : "name", j->name);
    add_text(j, "tls", ".");
    if (is(j, "master")) {
        add_master(j);
    } else if (is(j, "worker")) {
        add_worker(j);
    } else {
        add_supervisor(j);
    }

    at_buf_add(&j->text, "}\n", 3); /* with the end of the text */
    write_file(j, "config.json", (const char *)j->text.data, AT_PRIVATE);
    at_buf_free(&j->text);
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
    "Restart=always\n"                                                    \
    "RestartSec=2\n"                                                      \
    "\n"                                                                  \
    "[Install]\n"                                                         \
    "WantedBy=multi-user.target\n"

/**
 * Writes the file with which systemd can start it. A manager of one's own is
 * started by whoever runs it, as they like.
 * @param j  the job
 */
static void write_unit(const job *j) {
    char name[AT_ID_MAX + 32], text[2048];
    if (is(j, "manager")) {
        return;
    }

    /* systemd should never give up: a master may be away for long. */
    snprintf(name, sizeof name, "atlas-%s.service", j->part);
    snprintf(text, sizeof text, UNIT_FILE, j->part, j->part, j->part, name, j->part, j->part, j->part);
    write_file(j, name, text, AT_PUBLIC);
}

/**
 * Says what a manager of one's own does with its folder.
 * @param j  the job
 */
static void explain_own(const job *j) {
    printf("It is for the manager %s. Its config.json says which ID it has, where its\n", j->name);
    printf("certificate is, and which master it reaches: %s, which you may have to\n", AT_API_LISTEN);
    printf("change. The manager reads it itself, and is started however its operator\n");
    printf("likes; see docs/managers.md.\n");
}

/**
 * Says what to do with the folder.
 * @param j  the job
 */
static void explain(const job *j) {
    printf("Made the folder %s, of the cluster %s. Nothing has been started yet.\n\n", j->name, j->cluster->name);
    if (is(j, "manager")) {
        explain_own(j);
        return;
    }
    printf("Its settings are in %s/config.json. Those that are commented out have their\n", j->name);
    printf("defaults; change them there if they need to be different.\n\n");
    if (is(j, "master") && j->new_cluster && !j->host) {
        printf("First fill in \"address\" there: where others reach this master.\n\n");
    }

    printf("Copy it to %s, with the atlas program, and start it there:\n", j->host ? j->host : "the server");
    printf("  atlas %s %s\n", j->part, j->name);

    /* What else to know, which depends on the part. */
    if (is(j, "master") && !j->new_cluster) {
        printf("\nIt asks the first master to let it join. atlas masters shows it once it is in, and\n");
        printf("that it has a vote once it has caught up.\n");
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
    if (is(&j, "worker")) {
        make_lookup_certificate(&j);
    }
    write_settings(&j);
    write_unit(&j);
    explain(&j);

    free(j.ca);
    at_settings_free(&j.from);
    return 0;
}
