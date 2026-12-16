/* What a master's API and a manager tell each other: lines of JSON, as in
 * docs/managers.md. Nothing here does input or output. */
#ifndef ATLAS_LINES_H
#define ATLAS_LINES_H

#include "atlas/msg.h"

struct yyjson_doc;
struct yyjson_mut_doc;
struct yyjson_mut_val;

/* A line is an object with one key, which says what it is about: begin makes
 * it and gives that key's object; end adds the line to a buffer. */
struct yyjson_mut_val *at_line_begin(const char *key, struct yyjson_mut_doc **doc);
void                   at_line_end(at_buf *out, struct yyjson_mut_doc *doc);

/* ---- to the manager ---- */

/* What a manager that subscribes through the HTTP API is told first. */
typedef struct {
    const char     *stream;  /* the ID of the stream, for Atlas-Stream-Id */
    const char     *id;      /* the manager's */
    uint64_t        epoch;   /* of this instance of it */
    const char     *cluster; /* the cluster's name */
    uint64_t        instance, generation;
    const uint64_t *history; /* the instances it came from, from generation 0, and itself */
    size_t          nhistory;
} at_line_subscription;

/* Each adds a line to a buffer. */
void at_line_subscribed(at_buf *out, const at_line_subscription *s);
void at_line_heartbeat(at_buf *out);
void at_line_error(at_buf *out, const char *code, const char *message, const char *where);
void at_line_ready(at_buf *out);
void at_line_recovery(at_buf *out, const at_recovery_state *m);
void at_line_manager(at_buf *out, const at_manager_status *m);
void at_line_node(at_buf *out, const at_node_info *n);
void at_line_task(at_buf *out, const at_task_info *t);
void at_line_text(at_buf *out, const char *key, const void *text, size_t len);
void at_line_log(at_buf *out, const char *task, int ok, const void *text, size_t len);

/* The answer to a claim: accepted if there is no reason. */
void        at_line_claim(at_buf *out, const char *id, const char *reason, const char *task, const char *message);
const char *at_claim_reason(int code);
const char *at_claim_task(const at_claim_result *r, const at_claim *claim);

/* ---- from the manager ---- */

enum at_ask_kind {
    AT_ASK_CLAIM = 1,
    AT_ASK_STOP,
    AT_ASK_SEEN,
    AT_ASK_LOG,
    AT_ASK_DOCUMENT,
    AT_ASK_STATUS
};

typedef struct {
    struct yyjson_doc *doc; /* owns most text */
    int                kind;
    char              *id;    /* of the claim, as JSON; NULL if it has none */
    at_claim           claim; /* still without a number */
    const char        *text;  /* the task, the document or the status */
    size_t             len;
    uint32_t           lines;
    char               error[256];
} at_ask;

int  at_ask_parse(at_ask *a, const char *text, size_t len);
void at_ask_free(at_ask *a);

#endif
