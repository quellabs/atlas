/* What Atlas and a manager of one's own tell each other: lines of JSON, as in
 * docs/managers.md. Nothing here does input or output. */
#ifndef ATLAS_LINES_H
#define ATLAS_LINES_H

#include "atlas/msg.h"

struct yyjson_doc;

/* ---- to the manager ---- */

/* Each adds a line to a buffer. */
void at_line_start(at_buf *out, const char *id, const char *cluster);
void at_line_ready(at_buf *out);
void at_line_recovery(at_buf *out, const at_recovery_state *m);
void at_line_node(at_buf *out, const at_node_info *n);
void at_line_task(at_buf *out, const at_task_info *t);
void at_line_text(at_buf *out, const char *key, const void *text, size_t len);
void at_line_log(at_buf *out, const char *task, int ok, const void *text, size_t len);

/* The answer to a claim: accepted if there is no reason. */
void        at_line_claim(at_buf *out, const char *id, const char *reason, const char *task, const char *message);
const char *at_claim_reason(int code);

/* ---- from the manager ---- */

enum at_ask_kind {
    AT_ASK_CLAIM = 1,
    AT_ASK_STOP,
    AT_ASK_SEEN,
    AT_ASK_LOG,
    AT_ASK_DOCUMENT
};

typedef struct {
    struct yyjson_doc *doc; /* owns most text */
    int                kind;
    char              *id;    /* of the claim, as JSON; NULL if it has none */
    at_claim           claim; /* still without a number */
    const char        *text;  /* the task, or the document */
    size_t             len;
    uint32_t           lines;
    char               error[256];
} at_ask;

int  at_ask_parse(at_ask *a, const char *text, size_t len);
void at_ask_free(at_ask *a);

#endif
