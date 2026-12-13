#include "upgrade/rollout.h"

#include "core/util.h"
#include "upgrade/fetch.h"
#include "upgrade/install.h"
#include "upgrade/updater.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define PLATFORMS_MAX 8
#define RETURN_MS     180000 /* for a server to come back as the new program */

/* A program that servers are to have. */
typedef struct {
    at_arena   arena;
    at_program info;
    uint8_t    signature[AT_MAX_SIGNATURE];
    char      *path;
} package;

static at_rollout_host host;
static package        *packages[PLATFORMS_MAX]; /* one for each platform */
static size_t          npackages;

/* The one that an admin is sending. */
static package  *loading;
static at_fetch *fetch;
static at_peer  *sender;
static uint64_t  request;

/* The server that is being upgraded. */
static int            busy;
static int            busy_role;
static char           busy_id[AT_ID_MAX + 1];
static const at_peer *busy_peer; /* NULL once that session has ended */
static uint64_t       busy_since;
static char           stopped[512]; /* why no other follows, or "" */

/* The managers that go without. They may be programs of someone else. */
static char   (*skipped)[AT_ID_MAX + 1];
static size_t nskipped;

/* ---- packages ---- */

/**
 * Frees a package.
 * @param p  the package, or NULL
 */
static void free_package(package *p) {
    if (!p) {
        return;
    }
    at_arena_free(&p->arena);
    free(p->path);
    free(p);
}

/**
 * Finds the program that servers of a kind are to have.
 * @param platform  the kind
 * @return          where its package is, or NULL
 */
static package **find_package(const char *platform) {
    for (size_t i = 0; i < npackages; i++) {
        if (strcmp(packages[i]->info.platform, platform) == 0) {
            return &packages[i];
        }
    }
    return NULL;
}

/**
 * Forgets which managers go without.
 */
static void forget_skipped(void) {
    free(skipped);
    skipped  = NULL;
    nskipped = 0;
}

/**
 * Starts using a package, in place of the one for the same platform.
 * @param p  the package, which is taken over
 */
static void use_package(package *p) {
    /* A new program starts a new upgrade: what stopped the last one, and
     * which managers went without it, no longer count. */
    stopped[0] = '\0';
    forget_skipped();

    /* It takes the place of the one for its platform, or else a free one,
     * if there is one. */
    package **old = find_package(p->info.platform);
    if (old) {
        free_package(*old);
        *old = p;
    } else if (npackages < PLATFORMS_MAX) {
        packages[npackages++] = p;
    } else {
        free_package(p);
    }
}

/**
 * Decodes a package.
 * @param data  the bytes
 * @param len   how many
 * @return      the package, or NULL
 */
static package *make_package(const uint8_t *data, size_t len) {
    package *p = at_xcalloc(1, sizeof *p);
    if (at_decode_program(&p->arena, data, len, &p->info) != AT_OK) {
        free_package(p);
        return NULL;
    }
    memcpy(p->signature, p->info.signature, p->info.signature_len);
    p->info.signature = p->signature;
    return p;
}

/**
 * Checks whether two programs are the same.
 * @param a  one
 * @param b  the other
 * @return   nonzero if they are
 */
static int same(const at_program *a, const at_program *b) {
    return memcmp(a->hash, b->hash, AT_HASH) == 0;
}

/**
 * Starts looking after upgrades.
 * @param h  what this needs from the master, which is copied
 */
void at_rollout_start(const at_rollout_host *h) {
    at_buf            b  = { 0 };
    const at_program *us = at_install_record();
    host                 = *h;

    /* If we were upgraded this way, others can get our own program from us. */
    if (us && at_encode_program(&b, us) == AT_OK) {
        package *p = make_package(b.data, b.len);
        if (p) {
            p->path = at_install_file("");
            use_package(p);
        }
    }
    at_buf_free(&b);
}

/**
 * Forgets about the program that was being sent.
 */
static void stop_loading(void) {
    at_fetch_free(fetch);
    free_package(loading);
    fetch   = NULL;
    loading = NULL;
    sender  = NULL;
}

/**
 * Stops looking after upgrades.
 */
void at_rollout_stop(void) {
    stop_loading();
    forget_skipped();
    while (npackages) {
        free_package(packages[--npackages]);
    }
}

/* ---- getting a program from an admin ---- */

/**
 * Checks whether all servers that are connected speak a language.
 * @param oldest  the language, or a newer one
 * @return        nonzero if they do
 */
static int all_speak(int oldest) {
    size_t             n   = 0;
    at_rollout_server *all = host.servers(&n);
    int                ok  = 1;
    for (size_t i = 0; i < n; i++) {
        ok = ok && (!all[i].peer || at_peer_version(all[i].peer) >= oldest);
    }
    free(all);
    return ok;
}

/**
 * Checks whether a program is one that the cluster can have.
 * @param p  the program
 * @return   NULL, or why not
 */
static const char *refuse(const at_program *p) {
    /* Only a program that this cluster's CA has signed is trusted. */
    if (!at_net_tls(host.net)) {
        return "this cluster has no certificates, so nobody can tell who made that program";
    }
    if (!at_program_signed(p, host.net)) {
        return "that program is not signed by this cluster's CA";
    }

    /* It has to work together with this master and the servers that are
     * connected, and read what the masters have saved. */
    if (p->oldest > AT_PROTOCOL_VERSION || p->protocol < AT_PROTOCOL_OLDEST) {
        return "that version cannot work together with this one";
    }
    if (!all_speak(p->oldest)) {
        return "that version cannot work together with that of some servers, which have to be upgraded to this one first";
    }
    if (p->state < host.version() || p->state_oldest > host.version()) {
        return "that version cannot read what the masters have saved";
    }

    /* It may not be older than the one that servers of its kind are to have. */
    package *const *old = find_package(p->platform);
    if (old && p->made < (*old)->info.made) {
        return "a newer program has been sent since";
    }
    return NULL;
}

/**
 * Finds out whether we have a program already, or else starts getting it.
 * @param p  its package
 * @return   0 if it has yet to come
 */
static int have_program(package *p) {
    /* It may be in place already: another part of Atlas on this machine may
     * have been upgraded. */
    if (at_install_present(&p->info)) {
        p->path = at_install_file("");

        /* We may be that program, installed by hand. */
        if (same(&p->info, at_install_self()) && !at_install_remember(&p->info)) {
            at_log("warning: cannot write in the directory of the program");
        }
        return 1;
    }

    /* It may be the one that servers of its kind are to have already, if
     * its file is still there. */
    package *const *old = find_package(p->info.platform);
    if (old && same(&(*old)->info, &p->info)) {
        at_program_file there;
        p->path = at_xcalloc(1, strlen((*old)->path) + 1);
        strcpy(p->path, (*old)->path);
        if (at_program_read(&there, p->path) && same(&there.info, &p->info)) {
            return 1;
        }
        free(p->path);
    }

    /* Otherwise it is to be fetched, into a file for its platform. */
    char suffix[AT_ID_MAX + 2];
    snprintf(suffix, sizeof suffix, ".%s", p->info.platform);
    p->path = at_install_file(suffix);
    return 0;
}

/**
 * Handles an admin's program.
 * @param from  the admin
 * @param f     the message
 * @return      0 if the message is not acceptable
 */
static int got_program(at_peer *from, const at_frame *f) {
    at_line  line = { NULL, from };
    package *p    = make_package(f->data, f->len);
    if (!p) {
        return 0;
    }

    /* The admin gets an answer at once if the program is refused. */
    const char *error = loading ? "another program is being sent" : refuse(&p->info);
    if (error) {
        at_line_answer(line, AT_MSG_UPGRADE_RESULT, f->request_id, error);
        free_package(p);
        return 1;
    }

    /* Or if we have it already. */
    if (have_program(p)) {
        at_line_answer(line, AT_MSG_UPGRADE_RESULT, f->request_id, NULL);
        use_package(p);
        return 1;
    }

    /* Otherwise the admin is asked for it, piece by piece. */
    fetch = at_fetch_start(&p->info, p->path, line);
    if (!fetch) {
        at_line_answer(line, AT_MSG_UPGRADE_RESULT, f->request_id, "the leading master cannot write in the directory of its program");
        free_package(p);
        return 1;
    }

    loading = p;
    sender  = from;
    request = f->request_id;
    return 1;
}

/**
 * Handles a piece of an admin's program.
 * @param from  the admin
 * @param f     the message
 */
static void got_piece(const at_peer *from, const at_frame *f) {
    /* A piece from someone else, or when nothing is being sent, is ignored. */
    int result = fetch && from == sender ? at_fetch_got(fetch, f) : AT_FETCH_MORE;
    if (result == AT_FETCH_MORE) {
        return;
    }

    /* The admin learns whether the program arrived whole; if it did, the
     * servers are to have it. */
    at_line_answer((at_line){ NULL, sender }, AT_MSG_UPGRADE_RESULT, request, result == AT_FETCH_DONE ? NULL : "the program did not arrive in one piece");
    if (result == AT_FETCH_DONE) {
        at_log("upgrading the cluster to Atlas %s", loading->info.release);
        use_package(loading);
        loading = NULL;
    }
    stop_loading();
}

/* ---- telling how it goes ---- */

/**
 * Checks whether a server is the one that is being upgraded.
 * @param role  its role
 * @param id    its ID
 * @return      nonzero if it is
 */
static int is_busy(int role, const char *id) {
    return busy && role == busy_role && strcmp(id, busy_id) == 0;
}

/**
 * Checks whether a server goes without the upgrade.
 * @param s  the server
 * @return   nonzero if it does
 */
static int is_skipped(const at_rollout_server *s) {
    for (size_t i = 0; s->role == AT_ROLE_MANAGER && i < nskipped; i++) {
        if (strcmp(skipped[i], s->id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Tells how far a server is.
 * @param s  the server
 * @param p  the program that it has, or NULL if it is not connected
 * @return   an at_server_state
 */
static int state_of(const at_rollout_server *s, const at_program *p) {
    if (!p) {
        return is_busy(s->role, s->id) ? AT_SERVER_BUSY : AT_SERVER_AWAY;
    }
    package *const *wanted = find_package(p->platform);
    if (same(p, wanted ? &(*wanted)->info : at_install_self())) {
        return s->ready ? AT_SERVER_DONE : AT_SERVER_BUSY;
    }
    if (!wanted || p->made > (*wanted)->info.made || is_skipped(s)) {
        return AT_SERVER_OTHER;
    }
    return is_busy(s->role, s->id) ? AT_SERVER_BUSY : AT_SERVER_WAITS;
}

/**
 * Tells which program a server has.
 * @param s  the server
 * @return   the program, or NULL if it is not connected
 */
static const at_program *program_of(const at_rollout_server *s) {
    if (s->us) {
        return at_install_self();
    }
    return s->peer ? at_peer_program(s->peer) : NULL;
}

/**
 * Tells an admin how all servers are doing.
 * @param to  the admin
 * @param f   its question
 */
static void send_servers(at_peer *to, const at_frame *f) {
    size_t             n     = 0;
    at_rollout_server *all   = host.servers(&n);
    at_server_info    *infos = at_xcalloc(n + 1, sizeof *infos);
    for (size_t i = 0; i < n; i++) {
        const at_program *p = program_of(&all[i]);
        infos[i]            = (at_server_info){ (uint8_t)all[i].role, all[i].id, p ? p->release : "", p ? p->platform : "", (uint8_t)state_of(&all[i], p) };
    }

    at_server_list m = { stopped, infos, (uint32_t)n };
    at_buf         b = { 0 };
    if (at_encode_server_list(&b, &m) == AT_OK) {
        at_peer_send(to, AT_MSG_SERVERS, f->request_id, &b);
    }
    at_buf_free(&b);
    free(infos);
    free(all);
}

/* ---- one server after the other ---- */

/**
 * Stops upgrading, because a server could not be upgraded.
 * @param why  what is wrong with it
 */
static void stop_upgrading(const char *why) {
    static const char *const roles[] = { [AT_ROLE_WORKER] = "worker", [AT_ROLE_MANAGER] = "manager", [AT_ROLE_ADMIN] = "admin", [AT_ROLE_MASTER] = "master" };
    snprintf(stopped, sizeof stopped, "%s %s: %s", roles[busy_role], busy_id, why);
    at_log("the upgrade has stopped: %s", stopped);
    busy = 0;
}

/**
 * Gives up on a server that has not come back. A manager may be a program
 * that does not know about upgrades, which must not keep the others from it.
 */
static void give_up(void) {
    if (busy_role != AT_ROLE_MANAGER) {
        stop_upgrading("it has not come back as the new program");
        return;
    }
    at_log("manager %s has not come back as the new program; the upgrade goes on without it", busy_id);
    skipped = at_xrealloc(skipped, (nskipped + 1) * sizeof *skipped);
    snprintf(skipped[nskipped++], sizeof *skipped, "%s", busy_id);
    busy = 0;
}

/**
 * Handles what a server says is wrong.
 * @param from  the server
 * @param f     the message
 * @return      0 if the message is not acceptable
 */
static int got_result(const at_peer *from, const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result m;
    int              ok = at_decode_master_result(&arena, f->data, f->len, &m) == AT_OK;
    if (ok && !m.ok && busy && from == busy_peer) {
        stop_upgrading(m.message);
    }
    at_arena_free(&arena);
    return ok;
}

/**
 * Gives a server a piece of the program it is fetching.
 * @param to  the server
 * @param f   its request
 */
static void give_piece(at_peer *to, const at_frame *f) {
    for (size_t i = 0; i < npackages; i++) {
        if (at_fetch_give(f, &packages[i]->info, packages[i]->path, (at_line){ NULL, to })) {
            return;
        }
    }
}

/**
 * Handles a message about upgrading.
 * @param p  the peer that it is from
 * @param f  the message
 * @return   0 if the message is not acceptable, or -1 if it is about something
 *           else
 */
int at_rollout_message(at_peer *p, const at_frame *f) {
    int admin = at_peer_role(p) == AT_ROLE_ADMIN;

    /* An admin sends programs, and asks how the servers are doing. */
    if (f->type == AT_MSG_UPGRADE && admin) {
        return got_program(p, f);
    }
    if (f->type == AT_MSG_PIECE && admin) {
        got_piece(p, f);
        return 1;
    }
    if (f->type == AT_MSG_SERVERS && admin) {
        send_servers(p, f);
        return 1;
    }

    /* A server says what went wrong, and fetches the program. */
    if (f->type == AT_MSG_UPGRADE_RESULT && !admin) {
        return got_result(p, f);
    }
    if (f->type == AT_MSG_PIECE_GET && !admin) {
        give_piece(p, f);
        return 1;
    }
    return -1;
}

/**
 * Called when a peer has disconnected.
 * @param p  the peer
 */
void at_rollout_closed(const at_peer *p) {
    if (p == sender) {
        stop_loading();
    }
    if (p == busy_peer) {
        busy_peer = NULL;
    }
}

/**
 * Orders a server to upgrade.
 * @param s  the server
 */
static void order(const at_rollout_server *s) {
    at_buf          b      = { 0 };
    package *const *wanted = find_package(at_peer_program(s->peer)->platform);
    if (!wanted || at_encode_program(&b, &(*wanted)->info) != AT_OK) {
        return;
    }

    /* The time that it has to come back counts from the first order, not
     * from one that is repeated. */
    if (!is_busy(s->role, s->id)) {
        busy_since = uv_now(at_net_loop(host.net));
    }
    busy      = 1;
    busy_role = s->role;
    busy_peer = s->peer;
    snprintf(busy_id, sizeof busy_id, "%s", s->id);

    at_peer_send(s->peer, AT_MSG_UPGRADE, 0, &b);
    at_buf_free(&b);
}

/**
 * Looks how the server that is being upgraded is doing.
 * @param s  the server, or NULL if it is gone
 */
static void watch_busy(const at_rollout_server *s) {
    const at_program *p = s ? program_of(s) : NULL;
    if (p && state_of(s, p) == AT_SERVER_DONE) {
        busy = 0;
    } else if (uv_now(at_net_loop(host.net)) - busy_since > RETURN_MS) {
        give_up();
    } else if (p && s->peer != busy_peer && s->ready && state_of(s, p) == AT_SERVER_BUSY) {
        /* It was disconnected for another reason; or the spare of a
         * manager has taken over; or else it will say that the program
         * did not work. */
        order(s);
    }
}

/**
 * Upgrades this master, the last one.
 */
static void upgrade_us(void) {
    package *const *wanted = find_package(at_install_self()->platform);
    if (!wanted || same(&(*wanted)->info, at_install_self())) {
        return;
    }

    /* From here on, what goes wrong is told as this master's; a program
     * that did not work here before is not tried again. */
    busy_role = AT_ROLE_MASTER;
    snprintf(busy_id, sizeof busy_id, "%s", "that leads");
    if (at_install_refused(&(*wanted)->info)) {
        stop_upgrading("the new program did not work there, so the old one was put back");
        return;
    }

    /* The file becomes our program, unless that is in place already. */
    char       *fresh = at_install_file(".new");
    const char *error = NULL;
    if (!at_install_present(&(*wanted)->info)) {
        remove(fresh); /* Windows does not rename over it */
        error = rename((*wanted)->path, fresh) == 0 ? NULL : "cannot write in the directory of the program";
    }

    /* The updater does the rest, as on any other server; then this master
     * starts again as the new program. */
    if (!error) {
        error = at_updater_install(&(*wanted)->info);
    }
    if (error) {
        stop_upgrading(error);
    } else {
        host.restart();
    }
    free(fresh);
}

/**
 * Tells how soon a server has its turn.
 * @param s  the server
 * @return   its place in the order
 */
static int turn(const at_rollout_server *s) {
    return s->role == AT_ROLE_MASTER ? 0 : s->role == AT_ROLE_WORKER ? 1
                                                                     : 2;
}

/**
 * Upgrades the next server.
 * @param all  all servers
 * @param n    how many
 */
static void upgrade_next(const at_rollout_server *all, size_t n) {
    const at_rollout_server *next = NULL;
    int                      us   = 1; /* whether it is our turn */

    /* The next one is the server that waits and whose turn comes first.
     * This master is last, once no other is still busy. */
    for (size_t i = 0; i < n; i++) {
        const at_rollout_server *s = &all[i];
        const at_program        *p = program_of(s);
        if (s->us || !p) {
            continue;
        }

        int state = state_of(s, p);
        us        = us && state != AT_SERVER_BUSY; /* it has come back, but is not ready yet */
        if (state == AT_SERVER_WAITS && (!next || turn(s) < turn(next))) {
            next = s;
        }
    }

    if (next) {
        order(next);
    } else if (us) {
        upgrade_us();
    }
}

/**
 * Goes on with the upgrade, if there is one. To be called every second.
 * @param leading  whether this master leads
 */
void at_rollout_tick(int leading) {
    if (!leading) {
        busy = 0;
        stop_loading();
        forget_skipped();
        return;
    }
    if (!npackages || loading || stopped[0]) {
        return;
    }

    size_t                   n    = 0;
    at_rollout_server       *all  = host.servers(&n);
    const at_rollout_server *that = NULL;

    /* Find the server that is being upgraded, if it is still there. */
    for (size_t i = 0; i < n; i++) {
        that = is_busy(all[i].role, all[i].id) ? &all[i] : that;
    }

    if (busy) {
        watch_busy(that);
    } else {
        upgrade_next(all, n);
    }
    free(all);
}

/**
 * Tells whether no upgrade is going on, nor has stopped halfway. Then nobody
 * needs the program from before any more. Servers that are away do not count.
 * @return  nonzero if so
 */
int at_rollout_settled(void) {
    size_t             n   = 0;
    at_rollout_server *all = host.servers(&n);
    int                ok  = !busy && !loading && !stopped[0];
    for (size_t i = 0; i < n; i++) {
        int state = state_of(&all[i], program_of(&all[i]));
        ok        = ok && state != AT_SERVER_BUSY && state != AT_SERVER_WAITS;
    }
    free(all);
    return ok;
}
