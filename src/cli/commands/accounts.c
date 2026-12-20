#include "cli/commands/accounts.h"

#include "cli/password.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

static const char *name;                   /* the account */
static char        hash[AT_PASSWORD_HASH]; /* its scrambled password; "" to remove it */

/**
 * Asks to set or remove the account.
 * @param c  the session
 */
static void send_account(at_client *c) {
    at_document m = { name, (const uint8_t *)hash, (uint32_t)strlen(hash) };
    (void)c;
    at_admin_send_document(AT_MSG_ACCOUNT_SET, &m);
}

/**
 * Handles the answer whether the account has been set or removed.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_account(const at_frame *f) {
    at_arena arena = { 0 };
    if (f->type != AT_MSG_ACCOUNT_SET) {
        return 0;
    }

    at_master_result r = at_admin_result(f, &arena);
    if (!r.ok) {
        fprintf(stderr, "cannot %s the account %s: %s\n", *hash ? "set" : "remove", name, r.message);
    } else if (*hash) {
        printf("%s can log in to the web page with that password.\n", name);
    } else {
        printf("%s removed: it cannot log in to the web page any more, and its sessions have ended.\n", name);
    }

    at_admin_finish(!r.ok);
    at_arena_free(&arena);
    return 1;
}

/**
 * Asks for the accounts.
 * @param c  the session
 */
static void ask_accounts(at_client *c) {
    at_buf empty = { 0 };
    at_client_send(c, AT_MSG_ACCOUNTS, 0, &empty);
}

/**
 * Prints the accounts, one on each line.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_accounts(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    if (f->type != AT_MSG_ACCOUNTS) {
        return 0;
    }

    int ok = at_decode_document(&arena, f->data, f->len, &m) == AT_OK;
    if (ok && !m.len) {
        printf("There are no accounts. Add one with: atlas account add NAME\n");
    } else if (ok) {
        fwrite(m.data, 1, m.len, stdout);
    }
    at_admin_finish(!ok);
    at_arena_free(&arena);
    return 1;
}

static const at_command account = { .ready = send_account, .message = got_account };
static const at_command list    = { .ready = ask_accounts, .message = got_accounts };

/**
 * Reads atlas account add NAME, atlas account remove NAME or atlas accounts.
 * Adding one asks for its password first.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_accounts_parse(int argc, char **argv) {
    if (strcmp(argv[0], "accounts") == 0 && argc == 0) {
        return &list;
    }
    if (strcmp(argv[0], "account") != 0 || argc != 2 || (strcmp(argv[1], "add") != 0 && strcmp(argv[1], "remove") != 0)) {
        return NULL;
    }

    name = argv[2];
    if (!at_id_valid(name)) {
        at_misuse("atlas account --help", "\"%s\" cannot be the name of an account: small letters, digits, dots and dashes", name);
    }
    if (strcmp(argv[1], "add") == 0) {
        at_ask_password(name, hash);
    }
    return &account;
}
