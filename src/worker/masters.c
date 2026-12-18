#include "worker/masters.h"

#include "cli/config.h"
#include "core/util.h"
#include "upgrade/keeper.h"
#include "upgrade/updater.h"
#include "worker/label.h"
#include "worker/tasks/launch.h"
#include "worker/tasks/output.h"
#include "worker/tasks/poll.h"
#include "worker/tasks/pull.h"
#include "worker/tasks/stop.h"
#include "worker/tasks/tasks.h"
#include "worker/worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BACKOFF_MS 5000 /* when a master fails, the others must not declare us lost */

static int records_asked; /* a master asked for our tasks, which wait until the container system has told how they are */

/**
 * Finds out where other machines reach this one: at the address that it uses
 * to reach the master. That of the machine itself is of no use to others.
 * @param c     the session with the master
 * @param out   set to the address, or ""
 * @param size  room in out
 */
static void find_address(const at_client *c, char *out, size_t size) {
    at_conn_own_addr(at_client_conn(c), out, size);
    if (strncmp(out, "127.", 4) == 0 || strcmp(out, "::1") == 0) {
        *out = '\0';
    }
}

/**
 * Reports this node and its tasks to the master.
 * @param c  the session with the master
 */
static void send_report(at_client *c) {
    at_worker_settings *s = at_worker_settings_get();
    size_t              n = at_tasks_count();
    if (n > AT_MAX_REPORTED_TASKS) {
        at_die("too many containers to report");
    }

    at_task_status *list = at_xcalloc(n + 1, sizeof *list);
    n                    = 0;
    for (const at_worker_task *t = at_tasks_first(); t; t = t->next) {
        list[n++] = at_tasks_status(t);
    }

    /* Where others reach this machine, unless --address said so. */
    char found[64];
    find_address(c, found, sizeof found);
    at_node_report report = { s->os, s->arch, s->total, list, (uint32_t)n, s->volumes, s->nvolumes, s->address ? s->address : found, s->attributes, s->nattributes };

    at_buf b = { 0 };
    int    r = at_encode_node_report(&b, &report);
    if (r != AT_OK) {
        at_die("cannot encode the node report (%d)", r);
    }
    at_client_send(c, AT_MSG_NODE_REPORT, 0, &b);
    at_buf_free(&b);
    free(list);
}

/**
 * Sends the master all tasks, and then the report again: it has lost all that
 * it knew. A task that has not started yet is given up. The master could never
 * have it started again, as we do not tell all of it. One whose end the old
 * masters had on record is sent too, as they may have lost that.
 * @param c  the session with the master
 */
static void send_records(at_client *c) {
    for (at_worker_task *t = at_tasks_first(), *next; t; t = next) {
        next = t->next;
        if (t->state < AT_TASK_RUNNING) {
            t->stop = 1;
            at_stop_task(t);
            continue;
        }

        /* What the task is, as its container tells: see worker/label.h. */
        at_buf b = { 0 };
        if (at_label_read(t->record, t->owner, t->id, &b)) {
            at_client_send(c, AT_MSG_TASK_RECORD, 0, &b);
        } else {
            at_log("warning: the container of task %s/%s does not say what the task is; the master cannot take it over", t->owner, t->id);
        }
        at_buf_free(&b);
    }
    send_report(c);
}

/**
 * Sends the master our tasks, once it has asked for them, and the container system has told
 * whether each container that was taken over at startup still runs: the
 * report after them must say so (docs/recovery.md).
 */
void at_masters_checked(void) {
    if (!records_asked || at_tasks_unchecked()) {
        return;
    }
    records_asked = 0;
    send_records(at_worker_client());
}

/**
 * Called after every connect. Logins that tasks waited for are asked again.
 * @param c    the session with the master
 * @param ctx  not used
 */
static void on_ready(at_client *c, void *ctx) {
    (void)ctx;
    at_keeper_ready();
    at_log("connected to the master");
    send_report(c);
    at_pull_ask_again();
}

/**
 * Handles a message from the master about tasks.
 * @param f  the message
 * @return   nonzero if it was one
 */
static int about_tasks(const at_frame *f) {
    switch (f->type) {
    case AT_MSG_TASK_START:
        at_launch_message(f);
        return 1;

    case AT_MSG_TASK_STOP:
    case AT_MSG_TASK_FORGET:
        at_stop_message(f);
        return 1;

    case AT_MSG_LOGS:
        at_output_message(f);
        return 1;

    /* Logins for registries. */
    case AT_MSG_LOGIN:
        at_pull_login(f);
        return 1;

    case AT_MSG_LOGIN_CHECK:
        at_pull_check_login(f);
        return 1;

    default:
        return 0;
    }
}

/**
 * Handles a message from the master about the cluster: after a recovery (see
 * docs/recovery.md), and what this node keeps in case all masters are lost.
 * @param c  the session with the master
 * @param f  the message
 * @return   nonzero if it was one
 */
static int about_cluster(at_client *c, const at_frame *f) {
    switch (f->type) {
    case AT_MSG_RECORDS:
        records_asked = 1;
        at_masters_checked();
        return 1;

    case AT_MSG_JOINED:
        at_log("this node has joined the recovered cluster");
        at_client_joined(c);
        return 1;

    case AT_MSG_BLOCK_SET:
        at_client_set_blocks(c, f->data, f->len);
        return 1;

    default:
        return 0;
    }
}

/**
 * Handles a message from the master. Upgrades come first.
 * @param c    the session with the master
 * @param f    the message
 * @param ctx  not used
 */
static void on_message(at_client *c, const at_frame *f, void *ctx) {
    (void)ctx;
    int upgrade = at_updater_message(at_worker_net(), (at_line){ .client = c }, f);
    if (upgrade == AT_UPDATER_RESTART) {
        at_worker_stop();
        return;
    }
    if (upgrade != AT_UPDATER_OTHER) {
        return;
    }

    if (!about_tasks(f) && !about_cluster(c, f)) {
        at_log("ignoring message 0x%04x", f->type);
    }
}

/**
 * Called when the connection to the master is lost.
 * @param c       the session with the master
 * @param reason  why, an at_close_reason
 * @param ctx     not used
 */
static void on_down(at_client *c, int reason, void *ctx) {
    (void)c;
    (void)ctx;
    records_asked = 0; /* the next master asks again */
    at_log("lost the master (%s); tasks keep running", at_close_reason_name(reason));
}

/**
 * Called when the master refuses this worker for good.
 * @param c        the session with the master
 * @param code     why, an at_reject_code
 * @param message  the same in words
 * @param ctx      not used
 */
static void on_fatal(at_client *c, int code, const char *message, void *ctx) {
    (void)c;
    (void)code;
    (void)ctx;
    at_log("the master refused this worker: %s", message);
    at_worker_fail();
}

/**
 * Writes where the master that this worker is connected to is reached, into
 * the folder that containers mount as atlas.lookup: a program that starts
 * there asks that master for the others (docs/lookup.md). It is one address,
 * not the list, which the program keeps itself. Written before the master
 * can start a task here, so a container never starts before the file is there.
 * @param c    the session with the master
 * @param api  that master's API address
 * @param ctx  not used
 */
static void on_master(at_client *c, const char *api, void *ctx) {
    (void)c;
    (void)ctx;
    const char *dir = at_worker_volume(AT_LOOKUP_VOLUME);
    char        path[1024], text[AT_ADDR_MAX + 2];
    if (!dir) {
        return;
    }

    /* Replaced whole, so that a program never reads half of it. */
    snprintf(path, sizeof path, "%s/" AT_LOOKUP_MASTER, dir);
    int n = snprintf(text, sizeof text, "%s\n", api);
    if (n < 0 || (size_t)n >= sizeof text || !at_replace_file(path, text, (size_t)n, 0644)) {
        at_log("cannot write %s", path);
    }
}

/**
 * Starts the session with the masters, which reconnects by itself. Exits if
 * the settings for it are not valid.
 */
void at_masters_start(void) {
    static const at_client_handlers handlers = { on_ready, on_message, on_down, on_fatal, on_master };
    const at_worker_settings       *s        = at_worker_settings_get();
    at_client_options               o        = { .masters = s->masters, .nmasters = s->nmasters, .id = s->node, .role = AT_ROLE_WORKER, .max_backoff_ms = MAX_BACKOFF_MS, .instance_file = at_config_instance_file("worker") };
    at_client                      *client   = at_client_start(at_worker_net(), &o, &handlers, NULL);
    if (!client) {
        at_die("a master address or the node name is not valid; or a master is on another machine, which takes --tls");
    }
    at_worker_set_client(client);
}
