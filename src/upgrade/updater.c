#include "upgrade/updater.h"

#include "core/util.h"
#include "upgrade/fetch.h"
#include "upgrade/install.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The program that is on its way here. */
static at_arena   arena;
static at_program coming;
static uint8_t    signature[AT_MAX_SIGNATURE];
static at_fetch  *fetch;

/**
 * Forgets about the program that was on its way.
 */
static void forget(void) {
    at_fetch_free(fetch);
    at_arena_free(&arena);
    fetch = NULL;
}

/**
 * Puts a program in place, as far as this part can do so itself: the rest
 * happens once it has stopped.
 * @param p  the program, which is in the .new file or in place already
 * @return   NULL, or what is wrong
 */
const char *at_updater_install(const at_program *p) {
    char       *fresh   = at_install_file(".new");
    int         present = at_install_present(p);
    const char *error   = NULL;

    /* A program that is in place already needs no .new file; a new one has
     * to run on this machine. Either way, what the leader said of it is
     * saved. */
    if (present) {
        remove(fresh);
    } else if (!at_install_make_runnable(fresh)) {
        error = "the new program does not run on that machine";
    }
    if (!error && !at_install_remember(p)) {
        error = "cannot write in the directory of the program";
    }

    /* A program that cannot be used is removed; otherwise this part is to
     * be started again as the new program. */
    if (error) {
        remove(fresh);
    } else {
        at_log("upgrading to Atlas %s", p->release);
        at_install_restart();
    }
    free(fresh);
    return error;
}

/**
 * Checks whether a program is one that we want. What the leader says is not
 * enough: it must be signed, by someone who has the CA's key.
 * @param net  the network
 * @param p    the program
 * @return     NULL, or why not
 */
static const char *refuse(const at_net *net, const at_program *p) {
    if (!at_program_signed(p, net)) {
        return "the new program is not signed by this cluster's CA";
    }

    /* It has to be for this kind of machine, not older than ours, and not
     * one that did not work here before. */
    const at_program *self = at_install_self();
    if (strcmp(p->platform, self->platform) != 0) {
        return "the new program is for another kind of machine";
    }
    if (p->made < self->made) {
        return "that program is older than the one that is there";
    }
    if (at_install_refused(p)) {
        return "the new program did not work there, so the old one was put back";
    }
    return NULL;
}

/**
 * Tells the leader what is wrong.
 * @param line  the connection to the leader
 * @param why   what is
 * @return     an at_updater_result
 */
static int give_up(at_line line, const char *why) {
    at_log("not upgrading: %s", why);
    at_line_answer(line, AT_MSG_UPGRADE_RESULT, 0, why);
    forget();
    return AT_UPDATER_WORKS;
}

/**
 * Installs the program that has arrived.
 * @param line  the connection to the leader
 * @return   an at_updater_result
 */
static int install(at_line line) {
    const char *error = at_updater_install(&coming);
    if (error) {
        return give_up(line, error);
    }
    forget();
    return AT_UPDATER_RESTART;
}

/**
 * Handles the leader's order to upgrade.
 * @param net   the network
 * @param line  the connection to the leader
 * @param f     the message
 * @return      an at_updater_result
 */
static int ordered(const at_net *net, at_line line, const at_frame *f) {
    forget();
    if (at_decode_program(&arena, f->data, f->len, &coming) != AT_OK) {
        return give_up(line, "bad message from the master");
    }

    /* The signature points into the message: it gets a copy of its own. */
    memcpy(signature, coming.signature, coming.signature_len);
    coming.signature = signature;

    const char *error = refuse(net, &coming);
    if (error) {
        return give_up(line, error);
    }

    /* Another part of Atlas on this machine may have put it in place
     * already; otherwise it is fetched from the leader. */
    if (at_install_present(&coming)) {
        return install(line);
    }

    char *path = at_install_file(".new");
    fetch      = at_fetch_start(&coming, path, line);
    free(path);
    return fetch ? AT_UPDATER_WORKS : give_up(line, "cannot write in the directory of the program");
}

/**
 * Handles a message from the leader, if it is about upgrading.
 * @param net   the network
 * @param line  the connection to the leader
 * @param f     the message
 * @return      an at_updater_result
 */
int at_updater_message(const at_net *net, at_line line, const at_frame *f) {
    if (f->type == AT_MSG_UPGRADE) {
        return ordered(net, line, f);
    }
    if (f->type != AT_MSG_PIECE) {
        return AT_UPDATER_OTHER;
    }

    int result = fetch ? at_fetch_got(fetch, f) : AT_FETCH_MORE;
    if (result == AT_FETCH_FAILED) {
        return give_up(line, "the new program did not arrive in one piece");
    }
    return result == AT_FETCH_DONE ? install(line) : AT_UPDATER_WORKS;
}
