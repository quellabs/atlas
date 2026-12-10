#include "cli/install.h"

#include "atlas/tls.h"
#include "cli/config.h"
#include "cli/files.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define HELP        "atlas --help"
#define PROGRAM     "/usr/local/bin/atlas"
#define PROGRAM_MAX (256u * 1024u * 1024u)
#define FILE_LIMIT  (64u * 1024u)
#define STATE       "/var/lib/atlas"
#define FIRST       "/run/atlas-master.env" /* how to start a master, the first time */
#define WATCH_MS    4000                    /* longer than systemd waits before it restarts something */

/* What is to be installed. */
typedef struct {
    const char *part;
    const char *source; /* the file with settings, or NULL to keep the installed one */
    int         init;   /* it is the first master of a new cluster */
    char        folder[64], config[128], tls[128], unit[128];
    int         has_tls;
    char        next[256]; /* what to do to let a new master take part, or "" */
} job;

/**
 * Runs a command.
 *
 * @param before  the command, up to the name of the part
 * @param part    the part
 * @param after   the rest of it
 * @return        nonzero if it succeeded
 */
static int run(const char *before, const char *part, const char *after) {
    char command[256];
    snprintf(command, sizeof command, "%s%s%s", before, part, after);
    fflush(stdout);
    return system(command) == 0;
}

/**
 * Finds out what a part's files are called. Exits if there is no such part,
 * or no systemd.
 *
 * @param j     set to the job
 * @param part  the part's name
 */
static void set_up(job *j, const char *part) {
    static const char *const parts[] = { "master", "agent", "scheduler" };
    memset(j, 0, sizeof *j);
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        j->part = strcmp(part, parts[i]) == 0 ? parts[i] : j->part;
    }
    if (!j->part) {
        at_misuse(HELP, "\"%s\" is not master, agent or scheduler", part);
    }
    if (!at_path_exists("/run/systemd/system")) {
        at_misuse(HELP, "this takes Linux with systemd; elsewhere, let the machine start: atlas %s --config FILE", j->part);
    }

    snprintf(j->folder, sizeof j->folder, "/etc/atlas/%s", j->part);
    snprintf(j->config, sizeof j->config, "%s/config.json", j->folder);
    snprintf(j->tls, sizeof j->tls, "%s/tls", j->folder);
    snprintf(j->unit, sizeof j->unit, "/etc/systemd/system/atlas-%s.service", j->part);
}

/**
 * Writes a file. Exits if it cannot.
 *
 * @param path  the file
 * @param text  what to write
 */
static void write_text(const char *path, const char *text) {
    if (!at_replace_file(path, text, strlen(text), AT_PUBLIC)) {
        at_die("cannot write %s", path);
    }
}

/* ---- settings ---- */

/**
 * Checks certificates. Exits if they are not valid.
 *
 * @param dir  the directory they are in
 */
static void check_certificates(const char *dir) {
    char    error[512];
    at_tls *tls = at_tls_load(dir, error, sizeof error);
    if (!tls) {
        at_die("%s: %s", dir, error);
    }
    at_tls_free(tls);
}

/**
 * Finds out whether this is a new master, which has to be added to a cluster.
 *
 * @param j  the job
 * @param c  the master's options
 */
static void set_next(job *j, const at_config *c) {
    const char *name = at_config_option(c, "--name"), *address = at_config_option(c, "--address");
    const char *journal = at_config_option(c, "--journal");
    char        path[1024];
    journal = journal ? journal : "atlas.journal";
    snprintf(path, sizeof path, "%s%s", *journal == '/' ? "" : STATE "/", journal);
    if (strcmp(j->part, "master") != 0 || j->init || at_path_exists(path)) {
        return;
    }

    address = address ? address : at_config_option(c, "--listen");
    snprintf(j->next, sizeof j->next, "atlas masters add %s %s", name ? name : "m1", address ? address : "ADDRESS");
}

/**
 * Checks the settings, and only then puts them and the certificates in their
 * place. Exits if they are not valid.
 *
 * @param j  the job
 */
static void install_settings(job *j) {
    at_config c = { 0 };
    if (!j->source && !at_path_exists(j->config)) {
        at_misuse(HELP, "the first time, atlas install %s needs a file with its settings", j->part);
    }
    at_config_load(&c, j->part, j->source ? j->source : j->config);

    const char *dir = at_config_option(&c, "--tls");
    j->has_tls      = dir != NULL;
    if (dir) {
        check_certificates(j->source ? dir : j->tls);
    }

    if (j->source) {
        at_make_folder("/etc/atlas", 0755);
        at_make_folder(j->folder, 0700);
        at_copy_file(j->source, j->config, FILE_LIMIT, AT_PRIVATE);
    }
    if (dir && j->source) {
        at_copy_certificates(dir, j->tls);
    }
    set_next(j, &c);
    at_config_free(&c);
}

/* ---- systemd ---- */

/**
 * Puts this program in its place.
 */
static void copy_program(void) {
    char   exe[4096];
    size_t size = sizeof exe;
    if (uv_exepath(exe, &size) != 0) {
        at_die("cannot find this program");
    }
    if (strcmp(exe, PROGRAM) != 0) {
        at_copy_file(exe, PROGRAM, PROGRAM_MAX, AT_PROGRAM);
    }
}

/**
 * Tells systemd about a part.
 *
 * @param j  the job
 */
static void write_unit(const job *j) {
    char text[2048], tls[160] = "";
    int  is_master = strcmp(j->part, "master") == 0;
    if (j->has_tls) {
        snprintf(tls, sizeof tls, " --tls %s", j->tls);
    }

    /* It should never give up: a master may be away for long. */
    snprintf(text, sizeof text,
             "# Written by atlas install, which replaces it.\n"
             "[Unit]\n"
             "Description=Atlas %s\n"
             "After=network-online.target docker.service\n"
             "Wants=network-online.target\n"
             "StartLimitIntervalSec=0\n"
             "\n"
             "[Service]\n"
             "%s"
             "ExecStart=" PROGRAM " %s --config %s%s%s\n"
             "WorkingDirectory=" STATE "\n"
             "Restart=always\n"
             "RestartSec=2\n"
             "\n"
             "[Install]\n"
             "WantedBy=multi-user.target\n",
             j->part, is_master ? "EnvironmentFile=-" FIRST "\n" : "", j->part, j->config, tls, is_master ? " $ATLAS_START" : "");
    write_text(j->unit, text);
}

/**
 * Checks that a part keeps running.
 *
 * @param j  the job
 * @return   nonzero if it does
 */
static int keeps_running(const job *j) {
    for (int ms = 0; ms < WATCH_MS; ms += 500) {
        uv_sleep(500);
        if (!run("systemctl is-active --quiet atlas-", j->part, "")) {
            fprintf(stderr, "atlas %s does not keep running. The last it said:\n", j->part);
            run("journalctl -u atlas-", j->part, " -n 10 --no-pager -o cat >&2");
            return 0;
        }
    }
    return 1;
}

/**
 * Starts a part, also whenever the machine starts.
 *
 * @param j  the job
 * @return   nonzero if it runs
 */
static int start(const job *j) {
    /* A master that has lost its journal must not start a new cluster by
     * itself. So only its first start has this. */
    if (j->init) {
        write_text(FIRST, "ATLAS_START=--init\n");
    }

    int ok = run("systemctl daemon-reload && systemctl enable --quiet atlas-", j->part, "");
    ok     = ok && run("systemctl restart atlas-", j->part, "") && keeps_running(j);
    if (j->init) {
        remove(FIRST);
    }
    return ok;
}

/* ---- the commands ---- */

/**
 * Reads the arguments of the install command.
 *
 * @param j     set to the job
 * @param argc  number of arguments
 * @param argv  the arguments, after "install"
 */
static void read_args(job *j, int argc, char **argv) {
    static const char *const none[] = { NULL };
    if (!argc || argv[0][0] == '-') {
        at_misuse(HELP, "atlas install needs to know what: master, agent or scheduler");
    }
    set_up(j, argv[0]);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--init") == 0 && strcmp(j->part, "master") == 0) {
            j->init = 1;
        } else if (argv[i][0] != '-' && !j->source) {
            j->source = argv[i];
        } else {
            at_bad_option(HELP, none, argv[i], NULL);
        }
    }

    /* It may be the one that is installed. */
    char *real = j->source ? at_path_resolve(j->source) : NULL;
    if (real && strcmp(real, j->config) == 0) {
        j->source = NULL;
    }
    free(real);
}

/**
 * Installs a part, or a new version of it.
 *
 * @param argc  number of arguments
 * @param argv  the arguments, after "install"
 * @return      the exit status
 */
int at_install_command(int argc, char **argv) {
    job j;
    read_args(&j, argc, argv);
    if (!run("test -w /etc/systemd/system", "", "")) {
        at_die("you may not do this; try: sudo atlas install %s", j.part);
    }

    install_settings(&j);
    at_make_folder(STATE, 0700);
    copy_program();
    write_unit(&j);
    if (!start(&j)) {
        return 1;
    }

    printf("atlas %s runs, and starts with this machine.\n", j.part);
    printf("  settings  %s\n", j.config);
    printf("  log       journalctl -u atlas-%s\n", j.part);
    if (*j.next) {
        printf("\nIt is new, so it waits for your cluster to accept it. On your own computer:\n  %s\n", j.next);
        printf("If it is the very first master, start the cluster instead:\n  sudo atlas install master --init\n");
    }
    return 0;
}

/**
 * Stops a part, and does not start it any more.
 *
 * @param argc  number of arguments
 * @param argv  the arguments, after "uninstall"
 * @return      the exit status
 */
int at_uninstall_command(int argc, char **argv) {
    job j;
    if (argc != 1) {
        at_misuse(HELP, "atlas uninstall needs to know what: master, agent or scheduler");
    }
    set_up(&j, argv[0]);
    if (!at_path_exists(j.unit)) {
        at_misuse(HELP, "atlas %s is not installed", j.part);
    }

    if (!run("systemctl disable --quiet --now atlas-", j.part, "") || remove(j.unit) != 0) {
        at_die("cannot remove %s; this may take sudo", j.unit);
    }
    run("systemctl daemon-reload", "", "");
    printf("atlas %s has stopped. Its settings are still in %s.\n", j.part, j.folder);
    return 0;
}
