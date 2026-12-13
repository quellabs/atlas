/* The session of a command with the masters, as an admin. A command is a table
 * of handlers: the session connects, keeps the view of the cluster that the
 * master sends, and calls the command when something happens, until the
 * command finishes. */
#ifndef ATLAS_ADMIN_H
#define ATLAS_ADMIN_H

#include "atlas/session.h"
#include "cli/ask.h"
#include "core/view.h"

#define AT_HELP             "atlas --help"
#define AT_ADMIN_CONNECT_MS 10000

/* What a command wants when the connection is lost. */
enum at_admin_lost {
    AT_ADMIN_GIVE_UP,   /* the request may or may not have taken effect */
    AT_ADMIN_RECONNECT, /* the next master knows how it is going */
    AT_ADMIN_WAIT,      /* the command has set a deadline itself */
};

typedef void (*at_tick_cb)(void);

/* Only ready is needed; the session calls the others if they are there. */
typedef struct {
    void         (*ready)(at_client *c);         /* after every connect: ask for what the command needs */
    void         (*synced)(void);                /* the view of the cluster is complete */
    void         (*task)(const at_view_task *t); /* the master told about a task, once synced */
    int          (*message)(const at_frame *f);  /* any other message; nonzero if it was the command's */
    int          (*lost)(void);                  /* an at_admin_lost */
    at_answer_cb answer;                         /* what the person typed, after at_ask */
    void         (*done)(void);                  /* frees what the command holds */
} at_command;

int              at_admin_run(const at_command *cmd);
void             at_admin_finish(int status);
at_client       *at_admin_client(void);
at_net          *at_admin_net(void);
at_view         *at_admin_view(void);
int              at_admin_synced(void);
uint64_t         at_admin_now(void);
void             at_admin_watch(at_client *c);
at_master_result at_admin_result(const at_frame *f, at_arena *arena);
void             at_admin_send_document(uint16_t type, const at_document *m);
void             at_admin_send_name(uint16_t type, const char *name);
void             at_admin_deadline(uint64_t ms, const char *why);
void             at_admin_no_deadline(void);
void             at_admin_every(uint64_t first, uint64_t every, at_tick_cb cb);
int              at_admin_ticking(void);

#endif
