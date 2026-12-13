#include "cli/commands/certs.h"

#include "atlas/tls.h"
#include "cli/commands/connect.h"
#include "core/util.h"
#include "net/block.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <uv.h>

static at_block block;    /* what to block, or not any more */
static int      show_all; /* also what was done before */

/**
 * Signs what is to be blocked with our own key, as the masters check who did
 * it, and workers keep it. Whoever blocks their own ID does not shut out the
 * certificate that they use: only those made before it.
 * @param cert       our certificate
 * @param signature  room for the signature
 */
static void sign_block(const at_cert *cert, uint8_t signature[AT_MAX_SIGNATURE]) {
    const at_net *net     = at_admin_net();
    const char   *tls_dir = at_connect_tls_dir();
    at_signer     who;
    uint64_t      now = (uint64_t)time(NULL);
    block.cluster     = at_net_cluster(net);
    block.at          = now;
    block.until       = block.blocked ? now : 0;

    /* If that would shut out the certificate that signed it, block only
     * those made before it, and sign again. */
    for (int again = 0; again < 2; again++) {
        if (!at_block_sign(&block, cert, tls_dir, signature) || !at_block_check(at_net_tls(net), block.cluster, &block, cert, &who)) {
            at_die("cannot sign with your key in %s", tls_dir);
        }
        if (!block.blocked || strcmp(block.id, who.id) != 0 || block.until < who.made) {
            return;
        }
        block.until = who.made - 1;
    }
}

/**
 * Asks to block or unblock certificates, signed with our own.
 * @param c  the session
 */
static void send_block(at_client *c) {
    static uint8_t signature[AT_MAX_SIGNATURE];
    const char    *tls_dir = at_connect_tls_dir();
    at_buf         b = { 0 }, own = { 0 };
    if (!at_net_tls(at_admin_net()) || !at_cert_read(tls_dir, &own)) {
        at_die("blocking takes your certificate and key, and %s has none", tls_dir ? tls_dir : "this command");
    }

    at_cert      cert = { own.data, (uint32_t)own.len };
    at_block_set one  = { &block, 1, &cert, 1 };
    sign_block(&cert, signature);
    if (at_encode_block_set(&b, &one) != AT_OK) {
        at_misuse(AT_HELP, "\"%s\" is not an ID", block.id);
    }
    at_client_send(c, AT_MSG_BLOCK, 1, &b);
    at_buf_free(&b);
    at_buf_free(&own);
}

/**
 * Waits until the time up to which certificates are blocked is over, so that
 * one that is made next is a new one. That takes a second at most.
 */
static void outwait_block(void) {
    for (int i = 0; i < 30 && (uint64_t)time(NULL) <= block.until; i++) {
        uv_sleep(50);
    }
}

/**
 * Handles the answer to whether certificates could be blocked.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_blocked(const at_frame *f) {
    at_arena arena = { 0 };
    if (f->type != AT_MSG_BLOCK) {
        return 0;
    }

    at_master_result r = at_admin_result(f, &arena);

    if (r.ok && block.blocked) {
        outwait_block();
    }
    if (r.ok) {
        printf("%s\n", r.message);
    } else {
        fprintf(stderr, "cannot %s %s: %s\n", block.blocked ? "block" : "unblock", block.id, r.message);
    }
    at_admin_finish(!r.ok);
    at_arena_free(&arena);
    return 1;
}

/**
 * Asks which certificates are blocked.
 * @param c  the session
 */
static void ask_blocks(at_client *c) {
    at_buf empty = { 0 };
    at_client_send(c, AT_MSG_BLOCKS, 1, &empty);
}

/**
 * Writes a time.
 * @param out      set to the text
 * @param size     room in out
 * @param seconds  the time, in seconds since 1970
 */
static void show_time(char *out, size_t size, uint64_t seconds) {
    time_t           when = (time_t)seconds;
    const struct tm *tm   = gmtime(&when);
    if (!tm || !strftime(out, size, "%Y-%m-%d %H:%M:%S", tm)) {
        snprintf(out, size, "?");
    }
}

/**
 * Prints what was done about a certificate.
 * @param m  the block
 */
static void print_block(const at_block_info *m) {
    char until[32] = "", at[32], made[32];
    if (m->blocked) {
        show_time(until, sizeof until, m->until);
    }
    show_time(at, sizeof at, m->at);
    show_time(made, sizeof made, m->by_made);
    printf("%-20s %-10s %-20s %-20s %-20s %s\n", m->id, m->blocked ? "blocked" : "unblocked", until, at, m->by, made);
}

/**
 * Tells whether nothing was done about the same ID after a block.
 * @param list  what was done
 * @param i     the one to look at
 * @return      nonzero if it was the last
 */
static int is_last(const at_block_list *list, uint32_t i) {
    for (uint32_t k = i + 1; k < list->nblocks; k++) {
        if (strcmp(list->blocks[k].id, list->blocks[i].id) == 0) {
            return 0;
        }
    }
    return 1;
}

/**
 * Prints the blocked certificates. Only the last thing done about an ID
 * counts, unless all is asked.
 * @param f  the message, if it is the list
 * @return   nonzero if it was
 */
static int print_blocks(const at_frame *f) {
    at_arena      arena = { 0 };
    at_block_list list;
    if (f->type != AT_MSG_BLOCKS) {
        return 0;
    }
    if (at_decode_block_list(&arena, f->data, f->len, &list) != AT_OK) {
        at_die("bad message from the master");
    }

    printf("Times are in UTC.\n");
    printf("%-20s %-10s %-20s %-20s %-20s %s\n", "ID", "", "IF MADE UNTIL", "DONE AT", "BY", "WITH A CERTIFICATE MADE AT");
    for (uint32_t i = 0; i < list.nblocks; i++) {
        if (!show_all && (!list.blocks[i].blocked || !is_last(&list, i))) {
            continue;
        }
        print_block(&list.blocks[i]);
    }

    at_arena_free(&arena);
    at_admin_finish(0);
    return 1;
}

static const at_command change  = { .ready = send_block, .message = got_blocked };
static const at_command blocked = { .ready = ask_blocks, .message = print_blocks };

/**
 * Reads atlas cert block, unblock or blocked.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_certs_parse(int argc, char **argv) {
    if (strcmp(argv[0], "cert") != 0 || !argc) {
        return NULL;
    }

    if (strcmp(argv[1], "blocked") == 0 && (argc == 1 || (argc == 2 && strcmp(argv[2], "--all") == 0))) {
        show_all = argc == 2;
        return &blocked;
    }
    if (argc == 2 && (strcmp(argv[1], "block") == 0 || strcmp(argv[1], "unblock") == 0)) {
        block = (at_block){ .id = argv[2], .blocked = argv[1][0] == 'b' };
        return &change;
    }
    return NULL;
}
