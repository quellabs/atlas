/* The output of a task for the admins' web page: the leader asks the task's
 * worker, as for atlas logs, and answers the page when the worker answers
 * (docs/web.md). */
#ifndef ATLAS_MASTER_OUTPUT_H
#define ATLAS_MASTER_OUTPUT_H

#include "atlas/msg.h"
#include "web/http.h"

void at_output_ask(at_http_request *r, const at_task_ref *task);
int  at_output_got(uint64_t nonce, const char *node, const at_log_lines *m);
void at_output_gone(const at_http_request *r);
void at_output_stop(void);

#endif
