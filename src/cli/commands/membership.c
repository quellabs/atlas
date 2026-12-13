#include "cli/commands/membership.h"

#include "cli/ask.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

static const char *name;     /* the ID of the node, master or manager */
static int         trusting; /* the person said yes */
static int         yes;      /* --yes: do not ask */

/**
 * Asks to remove a node.
 * @param c  the session
 */
static void remove_node(at_client *c) {
    (void)c;
    at_admin_send_name(AT_MSG_NODE_REMOVE, name);
}

/**
 * Asks to remove a manager.
 * @param c  the session
 */
static void remove_manager(at_client *c) {
    (void)c;
    at_admin_send_name(AT_MSG_MANAGER_REMOVE, name);
}

/**
 * Handles the answer to whether a node or manager could be removed.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_removed(const at_frame *f) {
    at_arena arena = { 0 };
    if (f->type != AT_MSG_NODE_REMOVE && f->type != AT_MSG_MANAGER_REMOVE) {
        return 0;
    }

    at_master_result r = at_admin_result(f, &arena);
    if (r.ok) {
        printf("%s removed%s%s\n", name, *r.message ? "; " : "", r.message);
    } else {
        fprintf(stderr, "cannot remove %s: %s\n", name, r.message);
    }
    at_admin_finish(!r.ok);
    at_arena_free(&arena);
    return 1;
}

/**
 * Asks to remove a master.
 * @param c  the session
 */
static void remove_master(at_client *c) {
    (void)c;
    at_admin_send_name(AT_MSG_MASTER_REMOVE, name);
}

/**
 * Handles the answer to whether a master could be removed.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_master_result(const at_frame *f) {
    at_arena arena = { 0 };
    if (f->type != AT_MSG_MASTER_RESULT) {
        return 0;
    }

    at_master_result r = at_admin_result(f, &arena);
    if (r.ok) {
        printf("%s removed\n", name);
    } else {
        fprintf(stderr, "refused: %s\n", r.message);
    }
    at_arena_free(&arena);
    at_admin_finish(!r.ok);
    return 1;
}

/**
 * Asks which containers trusting a node would take over; or, once the person
 * has said yes, to trust it.
 * @param c  the session
 */
static void ask_trust(at_client *c) {
    (void)c;
    at_admin_send_name(trusting ? AT_MSG_NODE_TRUST : AT_MSG_NODE_CONTAINERS, name);
}

/**
 * Trusts the node, now that the person has said so.
 */
static void trust(void) {
    trusting = 1;
    at_admin_send_name(AT_MSG_NODE_TRUST, name);
}

/**
 * Prints what trusting a node takes over.
 * @param m  the containers
 */
static void print_containers(const at_trust_list *m) {
    printf("Node %s has these containers, which nothing shows to come from this cluster:\n", name);
    for (uint32_t i = 0; i < m->ntasks; i++) {
        const at_task_start *t = &m->tasks[i];
        printf("  %s/%-30s %s\n", t->owner, t->task.id, t->task.image);
    }

    if (m->others) {
        printf("And %u that do not say which task they are: they stay as they are.\n", (unsigned)m->others);
    }
    printf("\nTrusting it makes these tasks of this cluster, because you say so. First make sure that\n"
           "nothing else runs them: the cluster that it came from is not active any more.\n");
}

/**
 * Prints what trusting a node takes over, and asks whether to do that; or
 * takes --yes for that.
 * @param f  the message, an at_trust_list
 */
static void got_containers(const at_frame *f) {
    at_arena      arena = { 0 };
    at_trust_list m;
    if (at_decode_trust_list(&arena, f->data, f->len, &m) != AT_OK) {
        at_die("the master's answer is not valid");
    }

    if (*m.why) {
        fprintf(stderr, "cannot trust %s: %s\n", name, m.why);
        at_admin_finish(1);
        at_arena_free(&arena);
        return;
    }

    print_containers(&m);
    at_arena_free(&arena);
    if (yes) {
        trust();
        return;
    }
    printf("Trust %s? ", name);
    at_ask();
}

/**
 * Handles the person's answer.
 * @param line  the line, or NULL at the end of the input
 */
static void on_answer(const char *line) {
    if (line && strncmp(line, "yes", 3) == 0) {
        trust();
        return;
    }
    printf("%sNothing was done.\n", line ? "" : "\n");
    at_admin_finish(1);
}

/**
 * Handles the master's answer to trusting a node.
 * @param f  the message
 */
static void got_trusted(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = at_admin_result(f, &arena);
    if (r.ok) {
        printf("%s is trusted: its containers are taken over, and then it is up\n", name);
    } else {
        fprintf(stderr, "cannot trust %s: %s\n", name, r.message);
    }
    at_admin_finish(!r.ok);
    at_arena_free(&arena);
}

/**
 * Handles the master's messages about trusting a node.
 * @param f  the message
 * @return   nonzero if it was one
 */
static int trust_message(const at_frame *f) {
    if (f->type == AT_MSG_NODE_CONTAINERS) {
        got_containers(f);
        return 1;
    }
    if (f->type == AT_MSG_NODE_TRUST) {
        got_trusted(f);
        return 1;
    }
    return 0;
}

static const at_command node    = { .ready = remove_node, .message = got_removed };
static const at_command manager = { .ready = remove_manager, .message = got_removed };
static const at_command master  = { .ready = remove_master, .message = got_master_result };
static const at_command trusts  = { .ready = ask_trust, .message = trust_message, .answer = on_answer };

/**
 * Reads atlas nodes remove or trust, masters remove, or managers remove.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_membership_parse(int argc, char **argv) {
    const char *what     = argv[0];
    int         removing = argc == 2 && strcmp(argv[1], "remove") == 0;
    name                 = argc >= 2 ? argv[2] : NULL;
    if (strcmp(what, "nodes") == 0 && removing) {
        return &node;
    }
    if (strcmp(what, "nodes") == 0 && (argc == 2 || (argc == 3 && strcmp(argv[3], "--yes") == 0)) && strcmp(argv[1], "trust") == 0) {
        yes = argc == 3;
        return &trusts;
    }

    if (strcmp(what, "masters") == 0 && removing) {
        return &master;
    }
    if (strcmp(what, "managers") == 0 && removing) {
        return &manager;
    }
    return NULL;
}
