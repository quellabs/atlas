#include "master/api/processes.h"

#include "core/util.h"
#include "manager/lines.h"
#include "master/api/api.h"
#include "upgrade/register.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define EVENTS        "application/x-ndjson" /* lines of JSON */
#define PROCESSES_MAX 4096                   /* known at once; more are refused */

typedef struct process {
    struct process  *next;
    at_http_request *r; /* its registration; NULL while it is away */
    char             id[AT_ID_MAX + 1];
    char             number[17];
    char             address[64]; /* where it was last */
    at_arena         arena;
    at_buf           encoded; /* its program, into which that points */
    at_program       program;
    int              ready; /* it does its work */
    int              keep;  /* once away: it went while an upgrade went on, which it is to have */
} process;

static process *processes;
static int      stopping;

/* ---- finding and forgetting ---- */

/**
 * Finds a process.
 * @param id      the ID of its certificate
 * @param number  its number
 * @return        the process, or NULL
 */
static process *find(const char *id, const char *number) {
    for (process *p = processes; p; p = p->next) {
        if (strcmp(p->id, id) == 0 && strcmp(p->number, number) == 0) {
            return p;
        }
    }
    return NULL;
}

/**
 * Finds a process by its registration.
 * @param r  the request
 * @return   the process, or NULL
 */
static process *find_request(const void *r) {
    for (process *p = processes; p; p = p->next) {
        if (r && p->r == r) {
            return p;
        }
    }
    return NULL;
}

/**
 * Counts the processes that are known.
 * @return  how many
 */
static size_t count(void) {
    size_t n = 0;
    for (const process *p = processes; p; p = p->next) {
        n++;
    }
    return n;
}

/**
 * Frees a process.
 * @param p  the process
 */
static void free_process(process *p) {
    at_arena_free(&p->arena);
    at_buf_free(&p->encoded);
    free(p);
}

/**
 * Forgets processes.
 * @param which  0: those that are away; 1: those that are away and need not
 *               be kept; 2: all
 */
static void forget(int which) {
    for (process **at = &processes; *at;) {
        process *p = *at;
        if (which < 2 && (p->r || (which == 1 && p->keep))) {
            at = &p->next;
            continue;
        }
        *at = p->next;
        free_process(p);
    }
}

/**
 * Forgets one process.
 * @param old  the process
 */
static void drop(process *old) {
    for (process **at = &processes; *at; at = &(*at)->next) {
        if (*at == old) {
            *at = old->next;
            break;
        }
    }
    free_process(old);
}

/* ---- registrations ---- */

/**
 * Adds a line to a registration. One that cannot take it has ended.
 * @param p  the process
 * @param b  the line
 */
static void put(const process *p, const at_buf *b) {
    if (p->r && b->len) {
        at_http_send(p->r, b->data, b->len);
    }
}

/**
 * Ends a registration with a last line that says why. The process is away
 * from then on.
 * @param p        the process
 * @param code     why, in a word
 * @param message  for people
 */
static void end_registration(process *p, const char *code, const char *message) {
    const at_http_request *was = p->r;
    at_buf                 b   = { 0 };
    at_line_error(&b, code, message, NULL);
    put(p, &b);
    at_buf_free(&b);

    /* Sending may have found the connection gone. */
    if (p->r) {
        at_http_end(p->r);
    }
    p->r = NULL;
    at_rollout_closed(was);
}

/**
 * Lets a process in: its registration becomes a stream of lines.
 * @param p  the process, which is added to the others
 * @param r  its registration
 */
static void accept(process *p, at_http_request *r) {
    at_buf b  = { 0 };
    p->r      = r;
    p->next   = processes;
    processes = p;

    at_http_stream(r, EVENTS);
    at_register_registered(&b, p->number);
    put(p, &b);
    at_buf_free(&b);
}

/**
 * Reads a registration.
 * @param r  the request
 * @param v  what follows "register"
 * @return   the process, or NULL if it is not valid
 */
static process *read_registration(const at_http_request *r, yyjson_val *v) {
    const char *number = yyjson_get_str(yyjson_obj_get(v, "process"));
    yyjson_val *ready  = yyjson_obj_get(v, "ready");
    process    *p      = at_xcalloc(1, sizeof *p);
    if (!at_register_number(number) || !yyjson_is_bool(ready) || !at_register_program(v, &p->arena, &p->program, &p->encoded)) {
        free_process(p);
        return NULL;
    }

    snprintf(p->id, sizeof p->id, "%s", r->id);
    snprintf(p->number, sizeof p->number, "%s", number);
    snprintf(p->address, sizeof p->address, "%s", r->from);
    p->ready = yyjson_get_bool(ready);
    return p;
}

/**
 * Handles a registration: {"register": {"process", "program", "ready"}}. One
 * of a process that is known already takes the place of what it said before.
 * @param r  the request
 * @param v  what follows "register"
 */
static void registration(at_http_request *r, yyjson_val *v) {
    if (at_api_refuse_old_http(r)) {
        return;
    }

    process *p = read_registration(r, v);
    if (!p) {
        at_api_error(r, 400, "invalid", "register takes the \"process\", its \"program\" and whether it is \"ready\"", NULL);
        return;
    }

    /* The one from before goes. */
    process *old = find(p->id, p->number);
    if (old && old->r) {
        end_registration(old, "replaced", "this process has registered again");
    }
    if (old) {
        drop(old);
    }

    /* A limit, so that registrations cannot use up the master's memory:
     * processes that are away go first. */
    if (count() >= PROCESSES_MAX) {
        forget(0);
    }
    if (count() >= PROCESSES_MAX) {
        free_process(p);
        at_api_error(r, 503, "too_many", "too many processes are registered", NULL);
        return;
    }
    accept(p, r);
}

/* ---- calls ---- */

/**
 * Tells whether a manager has a process that is registered.
 * @param id  the ID of its certificate
 * @return    nonzero if so
 */
static int registered(const char *id) {
    for (const process *p = processes; p; p = p->next) {
        if (p->r && strcmp(p->id, id) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Gives a piece of a program that servers are to have: {"piece": {"hash",
 * "offset"}}. The answer is its bytes.
 * @param r  the request
 * @param v  what follows "piece"
 */
static void give_piece(at_http_request *r, yyjson_val *v) {
    at_piece want;
    if (!at_register_want(v, &want)) {
        at_api_error(r, 400, "invalid", "piece takes the \"hash\" of a program and an \"offset\"", NULL);
        return;
    }
    if (!registered(r->id)) {
        at_api_error(r, 403, "denied", "only a process that is registered gets programs", NULL);
        return;
    }

    uint8_t *data = at_xcalloc(1, AT_MAX_PIECE);
    uint32_t len  = at_rollout_read(&want, data);
    if (len) {
        at_http_answer(r, 200, "application/octet-stream", "", data, len);
    } else {
        at_api_error(r, 404, "not_found", "there is no such piece of a program that servers are to have", NULL);
    }
    free(data);
}

/**
 * Handles a process that does not take the program it was ordered to:
 * {"refused": {"process", "message"}}. That stops the upgrade.
 * @param r  the request
 * @param v  what follows "refused"
 */
static void refused(at_http_request *r, yyjson_val *v) {
    const char *number  = yyjson_get_str(yyjson_obj_get(v, "process"));
    const char *message = yyjson_get_str(yyjson_obj_get(v, "message"));
    if (!at_register_number(number) || !message) {
        at_api_error(r, 400, "invalid", "refused takes the \"process\" and a \"message\"", NULL);
        return;
    }

    /* Only a process of this certificate's. */
    const process *p = find(r->id, number);
    if (p && p->r) {
        at_rollout_refused(p->r, message);
    }
    at_http_answer(r, 202, "application/json", "", "{}", 2);
}

/**
 * Handles a request on AT_REGISTER_PATH, of a manager's certificate, while
 * this master leads: a registration, or a call that has one key.
 * @param r     the request
 * @param root  its JSON
 */
void at_processes_request(at_http_request *r, yyjson_val *root) {
    yyjson_val *v;
    if (yyjson_obj_size(root) != 1) {
        at_api_error(r, 400, "invalid", "a request has one key: register, piece or refused", NULL);
        return;
    }

    if ((v = yyjson_obj_get(root, "register"))) {
        registration(r, v);
    } else if ((v = yyjson_obj_get(root, "piece"))) {
        give_piece(r, v);
    } else if ((v = yyjson_obj_get(root, "refused"))) {
        refused(r, v);
    } else {
        at_api_error(r, 400, "invalid", "a request has one key: register, piece or refused", NULL);
    }
}

/* ---- what the master does with them ---- */

/**
 * Called when the connection of a request has gone: if it is a registration,
 * the process is away. Away it stays known only if an upgrade goes on, or has
 * stopped: as one that is to have the new program. It is forgotten later, as
 * this may be called while the processes are gone through.
 * @param r  the request
 * @return   nonzero if it was a registration
 */
int at_processes_gone(const at_http_request *r) {
    process *p = stopping ? NULL : find_request(r);
    if (!p) {
        return 0;
    }
    p->r    = NULL;
    p->keep = !at_rollout_settled();
    at_rollout_closed(r);
    return 1;
}

/**
 * Adds a line to every registration, such as a heartbeat.
 * @param b  the line
 */
void at_processes_send_all(const at_buf *b) {
    for (const process *p = processes; p; p = p->next) {
        put(p, b);
    }
}

/**
 * Orders a process to upgrade.
 * @param link     its registration
 * @param program  the program, encoded and signed
 */
void at_processes_order(const void *link, const at_buf *program) {
    const process *p = find_request(link);
    at_buf         b = { 0 };
    if (!p) {
        return;
    }
    at_register_order(&b, program);
    put(p, &b);
    at_buf_free(&b);
}

/**
 * Lists the processes for an upgrade.
 * @param out  set to them, if not NULL; room for all
 * @return     how many there are
 */
size_t at_processes_list(at_rollout_server *out) {
    size_t n = 0;
    for (const process *p = processes; p; p = p->next, n++) {
        if (!out) {
            continue;
        }
        out[n] = (at_rollout_server){ AT_ROLE_MANAGER, p->id, p->number, p->address, NULL, p->r, p->r ? &p->program : NULL, 0, p->ready };
    }
    return n;
}

/**
 * Forgets the processes that are away: a new upgrade begins.
 */
void at_processes_forget(void) {
    forget(0);
}

/**
 * Looks every second whether this master still leads. Once it does not, the
 * processes register with the leader instead, and this one forgets them.
 * @param leading  whether it leads
 */
void at_processes_tick(int leading) {
    if (leading) {
        forget(1);
        return;
    }
    for (process *p = processes; p; p = p->next) {
        if (!p->r) {
            continue;
        }
        end_registration(p, "not_leader", "this master leads no more");
    }
    forget(2);
}

/**
 * Forgets every process: the master stops, and its registrations end with
 * its connections.
 */
void at_processes_stop(void) {
    stopping = 1;
    forget(2);
}
