#include "cli/upgrade.h"

#include "cli/files.h"
#include "core/util.h"
#include "upgrade/fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HELP         "atlas --help"
#define AWAY_SECONDS 20 /* how long servers get to connect to another master */

static const char     *path; /* the new program, or NULL only to look */
static at_program_file program;
static uint8_t         signature[AT_MAX_SIGNATURE];
static int             sent;  /* the leader has it */
static int             quiet; /* for how many seconds nothing has happened */

/* A server that has yet to be upgraded, or had when we first heard of it. */
typedef struct {
    uint8_t role;
    char    id[AT_ID_MAX + 1];
    int     behind;
} seen;

static seen  *servers;
static size_t nservers;

/* ---- preparing ---- */

/**
 * Reads the new program, and signs it. Exits if it cannot.
 *
 * @param ca  the CA's directory
 */
static void prepare(const char *ca) {
    char *key = at_path_join(ca, "ca-key.pem");
    if (!at_path_exists(path)) {
        at_die("there is no file %s", path);
    }
    if (!at_program_read(&program, path)) {
        at_die("%s is not an Atlas program, or it is too old to be sent like this", path);
    }
    if (!at_path_exists(key)) {
        fprintf(stderr, "There is no %s. Servers only accept a program that is signed with that key.\n", key);
        fprintf(stderr, "  If it is somewhere else: --ca FOLDER\n");
        exit(1);
    }

    program.info.made = (uint64_t)time(NULL);
    if (!at_program_sign(&program.info, ca, signature)) {
        at_die("cannot sign the program with %s", key);
    }
    free(key);
}

/**
 * Reads the arguments of the upgrade command.
 *
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 */
void at_upgrade_args(int argc, char **argv) {
    static const char *const options[] = { "--ca", NULL };
    const char              *ca        = "ca";
    for (int i = 1; i <= argc; i++) {
        if (i < argc && strcmp(argv[i], "--ca") == 0) {
            ca = argv[++i];
        } else if (argv[i][0] == '-') {
            at_bad_option(HELP, options, argv[i], i < argc ? argv[i + 1] : NULL);
        } else if (path) {
            at_misuse(HELP, "atlas upgrade takes one program");
        } else {
            path = argv[i];
        }
    }
    if (path) {
        prepare(ca);
    }
}

/* ---- watching ---- */

/**
 * Names the role of a server.
 *
 * @param role  an at_role
 * @return      its name
 */
static const char *role_name(int role) {
    return role == AT_ROLE_MASTER ? "master" : role == AT_ROLE_WORKER ? "worker"
                                                                      : "supervisor";
}

/**
 * Says how a server is doing.
 *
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
        return "not connected; it is upgraded once it is back";
    case AT_SERVER_TOO_OLD:
        return "too old for this: replace its program by hand, once";
    default:
        return "has another program; if it is Atlas, upgrade with one for its kind of machine, or by hand";
    }
}

/**
 * Prints how a server is doing.
 *
 * @param s        the server
 * @param stopped  whether the upgrade has stopped
 */
static void print_server(const at_server_info *s, int stopped) {
    printf("%-10s  %-20s  %-10s  %-14s  %s\n", role_name(s->role), s->id, *s->release ? s->release : "-", *s->platform ? s->platform : "-", state_text(s, stopped));
}

/**
 * Finds what we know of a server.
 *
 * @param s  the server
 * @return   what we know
 */
static seen *remember(const at_server_info *s) {
    for (size_t i = 0; i < nservers; i++) {
        if (servers[i].role == s->role && strcmp(servers[i].id, s->id) == 0) {
            return &servers[i];
        }
    }
    servers = at_xrealloc(servers, (nservers + 1) * sizeof *servers);
    seen *n = &servers[nservers++];
    memset(n, 0, sizeof *n);
    n->role = s->role;
    snprintf(n->id, sizeof n->id, "%s", s->id);
    return n;
}

/**
 * Prints that a server has been upgraded, if it just has.
 *
 * @param s  the server
 */
static void note(const at_server_info *s) {
    seen *known = remember(s);
    if (s->state == AT_SERVER_WAITS || s->state == AT_SERVER_BUSY) {
        known->behind = 1;
    } else if (s->state == AT_SERVER_DONE && known->behind) {
        known->behind = 0;
        quiet         = 0;
        printf("Upgraded %s %s.\n", role_name(s->role), s->id);
        fflush(stdout);
    }
}

/**
 * Prints what has changed, and finds out whether the upgrade is done.
 *
 * @param m  how all servers are doing
 * @return   an exit status, or AT_UPGRADE_GOES_ON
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
        return AT_UPGRADE_GOES_ON;
    }
    for (uint32_t i = 0; i < m->nservers; i++) {
        if (m->servers[i].state != AT_SERVER_DONE) {
            print_server(&m->servers[i], 0);
        }
    }
    printf("The cluster runs Atlas %s.\n", program.info.release);
    return 0;
}

/**
 * Handles how all servers are doing.
 *
 * @param f  the message
 * @return   an exit status, or AT_UPGRADE_GOES_ON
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
        printf("%-10s  %-20s  %-10s  %-14s  %s\n", "SERVER", "NAME", "ATLAS", "MACHINE", "STATE");
        for (uint32_t i = 0; i < m.nservers; i++) {
            print_server(&m.servers[i], *m.stopped != 0);
        }
        if (*m.stopped) {
            printf("\nThe upgrade has stopped. %s\n", m.stopped);
        }
    }
    at_arena_free(&arena);
    if (result != AT_UPGRADE_GOES_ON) {
        free(servers);
        servers = NULL;
    }
    return result;
}

/* ---- the session ---- */

/**
 * Asks how all servers are doing.
 *
 * @param c  the session
 */
void at_upgrade_tick(at_client *c) {
    at_buf empty = { 0 };
    if (sent || !path) {
        at_client_send(c, AT_MSG_SERVERS, 0, &empty);
    }
}

/**
 * Called whenever we are connected to the leader: the next one needs the
 * program too.
 *
 * @param c  the session
 * @return   an exit status, or AT_UPGRADE_GOES_ON
 */
int at_upgrade_connected(at_client *c) {
    if (at_client_version(c) < 6) {
        fprintf(stderr, "The leading master is too old for this: replace the program on all servers by hand, once.\n");
        return 1;
    }

    quiet = 0;
    if (!path) {
        at_upgrade_tick(c);
        return AT_UPGRADE_GOES_ON;
    }
    if (!sent) {
        printf("Sending Atlas %s for %s.\n", program.info.release, program.info.platform);
        fflush(stdout);
    }
    sent     = 0;
    at_buf b = { 0 };
    if (at_encode_program(&b, &program.info) == AT_OK) {
        at_client_send(c, AT_MSG_UPGRADE, 0, &b);
    }
    at_buf_free(&b);
    return AT_UPGRADE_GOES_ON;
}

/**
 * Handles whether the leader has the program now.
 *
 * @param c  the session
 * @param f  the message
 * @return   an exit status, or AT_UPGRADE_GOES_ON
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
        at_upgrade_tick(c);
    } else {
        fprintf(stderr, "refused: %s\n", m.message);
    }
    at_arena_free(&arena);
    return ok ? AT_UPGRADE_GOES_ON : 1;
}

/**
 * Handles a message from the leader.
 *
 * @param c  the session
 * @param f  the message
 * @return   an exit status, or AT_UPGRADE_GOES_ON
 */
int at_upgrade_message(at_client *c, const at_frame *f) {
    if (f->type == AT_MSG_PIECE_GET && path) {
        at_fetch_give(f, &program.info, path, (at_line){ c, NULL });
    } else if (f->type == AT_MSG_UPGRADE_RESULT) {
        return got_result(c, f);
    } else if (f->type == AT_MSG_SERVERS) {
        return got_servers(f);
    }
    return AT_UPGRADE_GOES_ON;
}
