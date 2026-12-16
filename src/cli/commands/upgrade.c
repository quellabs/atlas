#include "cli/commands/upgrade.h"

#include "cli/files.h"
#include "cli/settings.h"
#include "core/util.h"
#include "upgrade/fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AWAY_SECONDS 20     /* how long servers get to connect to another master */
#define UPGRADE_MS   120000 /* for a master to return, if there is only one */
#define GOES_ON      (-1)   /* else it is done, and this is the exit status */

static const char     *path; /* the new program, or NULL only to look */
static at_program_file program;
static uint8_t         signature[AT_MAX_SIGNATURE];
static int             sent;  /* the leader has it */
static int             quiet; /* for how many seconds nothing has happened */

/* A server that has yet to be upgraded, or had when we first heard of it. */
typedef struct {
    uint8_t role;
    char    id[AT_ID_MAX + 1];
    char    process[AT_ID_MAX + 1]; /* of a manager; or "" */
    int     behind;
    int     done; /* it has been up to date */
} seen;

static seen  *servers;
static size_t nservers;

/* ---- preparing ---- */

/**
 * Reads the new program, and signs it with the CA of the current cluster:
 * servers accept only that. Exits if it cannot.
 */
static void prepare(void) {
    at_settings settings = { 0 };
    if (!at_path_exists(path)) {
        at_die("there is no file %s", path);
    }
    if (!at_program_read(&program, path)) {
        at_die("%s is not an Atlas program", path);
    }

    at_settings_read(&settings);
    char *ca          = at_settings_ca(&settings, AT_HELP);
    program.info.made = (uint64_t)time(NULL);
    if (!at_program_sign(&program.info, ca, signature)) {
        at_die("cannot sign the program with the key in %s", ca);
    }
    free(ca);
    at_settings_free(&settings);
}

/**
 * Reads the arguments of the upgrade command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
static void parse(int argc, char **argv) {
    for (int i = 1; i <= argc; i++) {
        if (argv[i][0] == '-') {
            at_misuse(AT_HELP, "atlas upgrade has no option %s", argv[i]);
        } else if (path) {
            at_misuse(AT_HELP, "atlas upgrade takes one program");
        } else {
            path = argv[i];
        }
    }
    if (path) {
        prepare();
    }
}

/* ---- watching ---- */

/**
 * Names the role of a server.
 * @param role  an at_role
 * @return      its name
 */
static const char *role_name(int role) {
    return role == AT_ROLE_MASTER ? "master" : role == AT_ROLE_WORKER ? "worker"
                                                                      : "manager";
}

/**
 * Says how a server is doing.
 * @param s        the server
 * @param stopped  whether the upgrade has stopped
 * @return         the same in words
 */
static const char *state_text(const at_server_info *s, int stopped) {
    switch (s->state) {
    case AT_SERVER_DONE:
        return "up to date";
    case AT_SERVER_WAITS:
        return stopped ? "not upgraded" : "waits for its turn";

    case AT_SERVER_BUSY:
        return "is being upgraded";
    case AT_SERVER_AWAY:
        return *s->process ? "away, not upgraded; a process that registers is upgraded then" : "not connected; it is upgraded once it is back";

    default:
        return "has another program; if it is Atlas, upgrade with one for its kind of machine, or by hand";
    }
}

/**
 * Says which process of a manager a server is: its number, and where it is.
 * @param s  the server
 * @return   the same in words, or "-" for a master or worker
 */
static const char *process_text(const at_server_info *s) {
    static char text[AT_ID_MAX + AT_ADDR_MAX + 8];
    if (!*s->process) {
        return "-";
    }
    snprintf(text, sizeof text, "%s at %s", s->process, *s->address ? s->address : "?");
    return text;
}

/**
 * Prints how a server is doing.
 * @param s        the server
 * @param stopped  whether the upgrade has stopped
 */
static void print_server(const at_server_info *s, int stopped) {
    printf("%-10s  %-20s  %-34s  %-10s  %-14s  %s\n", role_name(s->role), s->id, process_text(s), *s->release ? s->release : "-", *s->platform ? s->platform : "-", state_text(s, stopped));
}

/**
 * Finds what we know of a server.
 * @param s  the server
 * @return   what we know
 */
static seen *remember(const at_server_info *s) {
    for (size_t i = 0; i < nservers; i++) {
        if (servers[i].role == s->role && strcmp(servers[i].id, s->id) == 0 && strcmp(servers[i].process, s->process) == 0) {
            return &servers[i];
        }
    }

    /* A server that we hear of for the first time. */
    servers = at_xrealloc(servers, (nservers + 1) * sizeof *servers);
    seen *n = &servers[nservers++];
    memset(n, 0, sizeof *n);
    n->role = s->role;
    snprintf(n->id, sizeof n->id, "%s", s->id);
    snprintf(n->process, sizeof n->process, "%s", s->process);
    return n;
}

/**
 * Prints that a server has been upgraded, if it just has.
 * @param s  the server
 */
static void note(const at_server_info *s) {
    seen *known = remember(s);

    /* The leader calls a server that has the new program busy until it does
     * its work (upgrade/rollout.c), also when it has only connected again,
     * as to a new leader: that is no new upgrade. One that waits has another
     * program again. */
    if (s->state == AT_SERVER_WAITS || (s->state == AT_SERVER_BUSY && !known->done)) {
        known->behind = 1;
        return;
    }
    if (s->state != AT_SERVER_DONE) {
        return;
    }

    known->done = 1;
    if (!known->behind) {
        return;
    }
    known->behind = 0;
    quiet         = 0;
    printf("Upgraded %s %s%s%s.\n", role_name(s->role), s->id, *s->process ? ", process " : "", s->process);
    fflush(stdout);
}

/**
 * Prints what has changed, and finds out whether the upgrade is done.
 * @param m  how all servers are doing
 * @return   an exit status, or GOES_ON
 */
static int follow(const at_server_list *m) {
    int going = 0, away = 0;
    quiet++;
    for (uint32_t i = 0; i < m->nservers; i++) {
        uint8_t state = m->servers[i].state;
        going         = going || state == AT_SERVER_WAITS || state == AT_SERVER_BUSY;
        away          = away || state == AT_SERVER_AWAY;
        note(&m->servers[i]);
    }

    if (*m->stopped) {
        fprintf(stderr, "The upgrade has stopped. %s\n", m->stopped);
        fprintf(stderr, "Everything keeps running. To go on, or to go back, upgrade again, with the program that all servers are to have.\n");
        return 1;
    }
    if (going || (away && quiet < AWAY_SECONDS)) {
        return GOES_ON;
    }

    /* It is over: show the servers that are not up to date. */
    for (uint32_t i = 0; i < m->nservers; i++) {
        if (m->servers[i].state == AT_SERVER_DONE) {
            continue;
        }
        print_server(&m->servers[i], 0);
    }
    printf("The cluster runs Atlas %s.\n", program.info.release);
    return 0;
}

/**
 * Handles how all servers are doing.
 * @param f  the message
 * @return   an exit status, or GOES_ON
 */
static int got_servers(const at_frame *f) {
    at_arena       arena = { 0 };
    at_server_list m;
    if (at_decode_server_list(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    int result = 0;
    if (path) {
        result = follow(&m);
    } else {
        printf("%-10s  %-20s  %-34s  %-10s  %-14s  %s\n", "SERVER", "NAME", "PROCESS", "ATLAS", "MACHINE", "STATE");
        for (uint32_t i = 0; i < m.nservers; i++) {
            print_server(&m.servers[i], *m.stopped != 0);
        }
        if (*m.stopped) {
            printf("\nThe upgrade has stopped. %s\n", m.stopped);
        }
    }

    /* The message is done with; what we know of the servers too, once the
     * upgrade is over. */
    at_arena_free(&arena);
    if (result != GOES_ON) {
        free(servers);
        servers = NULL;
    }
    return result;
}

/* ---- the session ---- */

/**
 * Asks how all servers are doing.
 * @param c  the session
 */
static void ask_servers(at_client *c) {
    at_buf empty = { 0 };
    if (sent || !path) {
        at_client_send(c, AT_MSG_SERVERS, 0, &empty);
    }
}

/**
 * Called whenever we are connected to the leader: the next one needs the
 * program too.
 * @param c  the session
 * @return   an exit status, or GOES_ON
 */
static int connected(at_client *c) {
    quiet = 0;
    if (!path) {
        ask_servers(c);
        return GOES_ON;
    }

    /* Each leader that we connect to gets the program; we say so until one
     * has taken it. */
    if (!sent) {
        printf("Sending Atlas %s for %s.\n", program.info.release, program.info.platform);
        fflush(stdout);
    }
    sent = 0;

    at_buf b = { 0 };
    if (at_encode_program(&b, &program.info) == AT_OK) {
        at_client_send(c, AT_MSG_UPGRADE, 0, &b);
    }
    at_buf_free(&b);
    return GOES_ON;
}

/**
 * Handles whether the leader has the program now.
 * @param c  the session
 * @param f  the message
 * @return   an exit status, or GOES_ON
 */
static int got_result(at_client *c, const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result m;
    if (at_decode_master_result(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("bad message from the master");
    }

    int ok = m.ok;
    if (ok) {
        sent = 1;
        ask_servers(c);
    } else {
        fprintf(stderr, "refused: %s\n", m.message);
    }
    at_arena_free(&arena);
    return ok ? GOES_ON : 1;
}

/**
 * Handles a message from the leader.
 * @param c  the session
 * @param f  the message
 * @return   an exit status, or GOES_ON
 */
static int handle(at_client *c, const at_frame *f) {
    if (f->type == AT_MSG_PIECE_GET && path) {
        at_fetch_give(f, &program.info, path, (at_line){ .client = c });
        return GOES_ON;
    }
    if (f->type == AT_MSG_UPGRADE_RESULT) {
        return got_result(c, f);
    }
    if (f->type == AT_MSG_SERVERS) {
        return got_servers(f);
    }
    return GOES_ON;
}

/**
 * Asks again how all servers are doing.
 */
static void tick(void) {
    ask_servers(at_admin_client());
}

/**
 * Goes on with the upgrade, asking every second how it goes; or finishes.
 * @param result  the exit status, or GOES_ON
 */
static void step(int result) {
    if (result != GOES_ON) {
        at_admin_finish(result);
        return;
    }
    if (!at_admin_ticking()) {
        at_admin_every(1000, 1000, tick);
    }
}

/**
 * Called whenever we are connected to the leader.
 * @param c  the session
 */
static void ready(at_client *c) {
    step(connected(c));
}

/**
 * Handles the messages about the upgrade.
 * @param f  the message
 * @return   nonzero if it was one
 */
static int message(const at_frame *f) {
    if (f->type != AT_MSG_UPGRADE_RESULT && f->type != AT_MSG_PIECE_GET && f->type != AT_MSG_SERVERS) {
        return 0;
    }
    step(handle(at_admin_client(), f));
    return 1;
}

/**
 * Waits for a master when the connection is lost: the leader has its turn
 * too, or else another leads now.
 * @return  AT_ADMIN_WAIT
 */
static int lost(void) {
    at_admin_deadline(UPGRADE_MS, NULL);
    return AT_ADMIN_WAIT;
}

static const at_command upgrade = { .ready = ready, .message = message, .lost = lost };

/**
 * Reads atlas upgrade [FILE].
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not this one
 */
const at_command *at_upgrade_parse(int argc, char **argv) {
    if (strcmp(argv[0], "upgrade") != 0) {
        return NULL;
    }
    parse(argc, argv);
    return &upgrade;
}
