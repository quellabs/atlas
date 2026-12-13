#include "cli/commands/deploy.h"

#include "atlas/state.h"
#include "cli/commands/connect.h"
#include "cli/password.h"
#include "cli/progress.h"
#include "core/util.h"
#include "services/edit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static at_document document; /* its name is the supervisor's ID */
static at_services services;
static int         no_wait, replace;
static size_t      logins_done; /* how many of those in the settings the cluster has */
static int         deployed;
static int         supervisor_known, supervisor_there; /* whether we know that, and whether it is connected */
static at_progress progress;

/**
 * Reads the description of the services that a message has.
 * @param f      the message
 * @param arena  owns what is decoded
 * @param m      set to it
 * @return       nonzero if there is one, and it is not empty
 */
static int read_document(const at_frame *f, at_arena *arena, at_document *m) {
    return at_decode_document(arena, f->data, f->len, m) == AT_OK && m->len;
}

/**
 * Asks for the state of the cluster, and whether the supervisor is connected.
 */
static void watch_services(void) {
    supervisor_known = 0;
    at_admin_send_name(AT_MSG_MANAGER, document.name);
    at_admin_watch(at_admin_client());
}

/**
 * Handles the answer to whether the supervisor is connected.
 * @param f  the message
 */
static void got_supervisor(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r;
    if (at_decode_master_result(&arena, f->data, f->len, &r) == AT_OK) {
        supervisor_known = 1;
        supervisor_there = r.ok;
    }
    at_arena_free(&arena);
}

/**
 * Looks how the deploy is going, until all is well or something is stuck.
 * Every two seconds it asks again whether the supervisor is connected.
 */
static void on_progress(void) {
    static unsigned ticks;
    if (++ticks % 4 == 0) {
        at_admin_send_name(AT_MSG_MANAGER, document.name);
    }
    if (!at_admin_synced() || !supervisor_known) {
        return;
    }

    int r = at_progress_step(&progress, at_admin_view(), document.name, &services, supervisor_there, at_admin_now());
    if (r == AT_PROGRESS_DONE) {
        printf("all is well\n");
        at_admin_finish(0);
        return;
    }
    if (r == AT_PROGRESS_STUCK) {
        fprintf(stderr, "Deployed, but not all is well. The supervisor keeps trying; see atlas status and atlas logs.\n");
        at_admin_finish(1);
    }
}

/**
 * Deploys, now that we know what was deployed before: not if someone has
 * changed that on the web page.
 * @param f  the message with it
 */
static void deploy_over(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    int         some = read_document(f, &arena, &m);

    /* It would undo changes made on the web page: say which, and deploy
     * nothing. */
    if (some && at_edit_undone(stderr, (const char *)m.data, m.len, (const char *)document.data, document.len)) {
        fprintf(stderr, "Nothing has been deployed. To get the services as they are now: atlas services > FILE\n");
        fprintf(stderr, "To deploy this file all the same: atlas deploy --replace FILE\n");
        at_admin_finish(1);
    } else {
        at_admin_send_document(AT_MSG_DOCUMENT_SET, &document);
    }
    at_arena_free(&arena);
}

/**
 * Starts a deploy: first the cluster gets the logins for registries that are
 * in the settings, one by one.
 */
static void start_deploy(void) {
    const at_settings *settings = at_connect_settings();
    if (logins_done == settings->nlogins && replace) {
        at_admin_send_document(AT_MSG_DOCUMENT_SET, &document);
        return;
    }
    if (logins_done == settings->nlogins) {
        at_admin_send_name(AT_MSG_DOCUMENT_GET, document.name); /* to compare: see deploy_over */
        return;
    }

    at_buf b = { 0 };
    if (at_encode_login(&b, &settings->logins[logins_done]) == AT_OK) {
        at_client_send(at_admin_client(), AT_MSG_LOGIN_SET, 1, &b);
    }
    at_buf_free(&b);
}

/**
 * Handles the answer to a login, and goes on with the deploy if it was stored.
 * @param f  the message
 */
static void got_login(const at_frame *f) {
    at_arena         arena = { 0 };
    at_master_result r     = at_admin_result(f, &arena);
    if (!r.ok) {
        fprintf(stderr, "cannot log in to %s: %s\n", at_connect_settings()->logins[logins_done].registry, r.message);
        fprintf(stderr, "Nothing has been deployed. The logins are in .atlas/config.json, in your home directory.\n");
        at_admin_finish(1);
        at_arena_free(&arena);
        return;
    }

    /* On to the next login, or to the deploy itself. */
    if (*r.message) {
        printf("%s\n", r.message);
        fflush(stdout);
    }
    logins_done++;
    start_deploy();
    at_arena_free(&arena);
}

/**
 * Handles the news that the services have been stored, and follows how it
 * goes unless --no-wait.
 */
static void on_deployed(void) {
    deployed = 1;
    printf("deployed %zu services\n", services.n);
    fflush(stdout);
    if (no_wait) {
        at_admin_finish(0);
        return;
    }
    watch_services();
    at_admin_every(0, 500, on_progress);
}

/**
 * Starts the deploy, or after a reconnect only watches how it goes.
 * @param c  the session
 */
static void deploy_ready(at_client *c) {
    (void)c;
    if (deployed) {
        watch_services();
        return;
    }
    start_deploy();
}

/**
 * Remembers which tasks had ended before this deploy: they do not count
 * against it.
 */
static void note_ended(void) {
    at_view *view = at_admin_view();
    if (progress.started) {
        return;
    }
    for (size_t i = 0; i < view->ntasks; i++) {
        view->tasks[i]->ended_before = at_task_final(view->tasks[i]->info.status.state);
    }
}

/**
 * Handles the master's messages about the deploy.
 * @param f  the message
 * @return   nonzero if it was one
 */
static int deploy_message(const at_frame *f) {
    switch (f->type) {
    case AT_MSG_LOGIN_SET:
        got_login(f);
        return 1;

    case AT_MSG_DOCUMENT_GET:
        deploy_over(f);
        return 1;

    case AT_MSG_DOCUMENT_SET:
        on_deployed();
        return 1;

    case AT_MSG_MANAGER:
        got_supervisor(f);
        return 1;

    default:
        return 0;
    }
}

/**
 * Tells what to do when the connection is lost: once deployed, the next
 * master knows how it is going.
 * @return  an at_admin_lost
 */
static int deploy_lost(void) {
    return deployed ? AT_ADMIN_RECONNECT : AT_ADMIN_GIVE_UP;
}

/**
 * Frees the description of the services, and what was printed about them.
 */
static void deploy_done(void) {
    at_progress_free(&progress, &services);
    at_services_free(&services);
    free((char *)(uintptr_t)document.data);
}

/**
 * Asks for what was deployed.
 * @param c  the session
 */
static void ask_document(at_client *c) {
    (void)c;
    at_admin_send_name(AT_MSG_DOCUMENT_GET, document.name);
}

/**
 * Prints the description of the services, exactly as it was deployed.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int print_document(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    if (f->type != AT_MSG_DOCUMENT_GET) {
        return 0;
    }

    /* Byte for byte: Windows would otherwise turn each newline into two
     * characters. */
    int some = read_document(f, &arena, &m);
    if (some) {
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        fwrite(m.data, 1, m.len, stdout);
    } else {
        fprintf(stderr, "nothing has been deployed\n");
    }
    at_admin_finish(!some);
    at_arena_free(&arena);
    return 1;
}

/**
 * Asks for what was deployed, the state of the cluster, and whether the
 * supervisor is connected.
 * @param c  the session
 */
static void status_ready(at_client *c) {
    ask_document(c);
    watch_services();
}

/**
 * Remembers which services were deployed.
 * @param f  the message with their description
 */
static void got_services(const at_frame *f) {
    at_arena    arena = { 0 };
    at_document m;
    char        error[256];

    if (!read_document(f, &arena, &m)) {
        fprintf(stderr, "nothing has been deployed; see atlas deploy\n");
        at_admin_finish(1);
    } else if (!at_services_parse(&services, (const char *)m.data, m.len, error, sizeof error)) {
        fprintf(stderr, "what was deployed is not valid: %s\n", error);
        at_admin_finish(1);
    }
    at_arena_free(&arena);
}

/**
 * Handles the master's messages about the services.
 * @param f  the message
 * @return   nonzero if it was one
 */
static int status_message(const at_frame *f) {
    if (f->type == AT_MSG_DOCUMENT_GET) {
        got_services(f);
        return 1;
    }
    if (f->type == AT_MSG_MANAGER) {
        got_supervisor(f);
        return 1;
    }
    return 0;
}

/**
 * Prints how the services are doing, once the view is complete.
 */
static void print_status(void) {
    at_admin_finish(!at_progress_print(at_admin_view(), document.name, &services, supervisor_there));
}

/**
 * Sends the password: the secret of the supervisor whose page it is for.
 * @param c  the session
 */
static void send_password(at_client *c) {
    (void)c;
    at_admin_send_document(AT_MSG_SECRET_SET, &document);
}

/**
 * Handles whether the password has been stored.
 * @param f  the message, if it is that
 * @return   nonzero if it was
 */
static int got_password(const at_frame *f) {
    at_arena arena = { 0 };
    if (f->type != AT_MSG_SECRET_SET) {
        return 0;
    }

    at_master_result r = at_admin_result(f, &arena);
    if (r.ok) {
        printf("The password is set. The web page is on the server of the supervisor, at port 7480:\n");
        printf(at_connect_tls_dir() ? "  https://SERVER:7480\n" : "  http://127.0.0.1:7480\n");
    } else {
        fprintf(stderr, "The password has not been set: %s\n", r.message);
    }
    at_admin_finish(!r.ok);
    at_arena_free(&arena);
    return 1;
}

static const at_command deploy   = { .ready = deploy_ready, .synced = note_ended, .message = deploy_message, .lost = deploy_lost, .done = deploy_done };
static const at_command show     = { .ready = ask_document, .message = print_document };
static const at_command status   = { .ready = status_ready, .synced = print_status, .message = status_message, .done = deploy_done };
static const at_command password = { .ready = send_password, .message = got_password, .done = deploy_done };

/**
 * Reads the services to deploy. The masters do not look at them, so mistakes
 * have to be found here.
 * @param path  the file they are in
 */
static void read_services(const char *path) {
    char        error[256];
    size_t      len;
    const char *text = at_read_file(path, AT_MAX_DOCUMENT, &len);
    if (!text) {
        at_die("cannot read %s, or it is too large", path);
    }

    if (!at_services_parse(&services, text, len, error, sizeof error)) {
        fprintf(stderr, "%s: %s\n", path, error);
        exit(1);
    }
    document.data = (const uint8_t *)text;
    document.len  = (uint32_t)len;
}

/**
 * Reads the arguments of the deploy command.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if they are not right
 */
static const at_command *parse_deploy(int argc, char **argv) {
    for (; argc && argv[1][0] == '-'; argc--, argv++) {
        if (strcmp(argv[1], "--no-wait") == 0) {
            no_wait = 1;
        } else if (strcmp(argv[1], "--replace") == 0) {
            replace = 1;
        } else {
            return NULL;
        }
    }

    if (argc != 1 && argc != 2) {
        return NULL;
    }
    document.name = argc == 2 ? argv[2] : "services";
    read_services(argv[1]);
    return &deploy;
}

/**
 * Reads the password command. The password is asked for now, before anything
 * is sent.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command
 */
static const at_command *parse_password(int argc, char **argv) {
    document.name = argc ? argv[1] : "services";
    if (!at_id_valid(document.name)) {
        at_misuse(AT_HELP, "\"%s\" is not the ID of a supervisor", document.name);
    }
    document.data = (const uint8_t *)at_ask_password();
    document.len  = (uint32_t)strlen((const char *)document.data);
    return &password;
}

/**
 * Reads a command about services. The ID of their supervisor is "services"
 * unless another is given.
 * @param argc  number of arguments after its name
 * @param argv  the name, and the arguments
 * @return      the command, or NULL if it is not one of these, or its
 *              arguments are not right
 */
const at_command *at_deploy_parse(int argc, char **argv) {
    const char *name = argv[0];
    if (strcmp(name, "deploy") == 0) {
        return parse_deploy(argc, argv);
    }
    if (strcmp(name, "password") == 0 && argc <= 1) {
        return parse_password(argc, argv);
    }

    if ((strcmp(name, "services") == 0 || strcmp(name, "status") == 0) && argc <= 1) {
        document.name = argc ? argv[1] : "services";
        return name[1] == 'e' ? &show : &status;
    }
    return NULL;
}
