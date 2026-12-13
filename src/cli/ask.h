/* Asking a person something while the loop goes on: the answer is read on a thread of its own. */
#ifndef ATLAS_CLI_ASK_H
#define ATLAS_CLI_ASK_H

#include <uv.h>

typedef void (*at_answer_cb)(const char *line); /* NULL at the end of the input */

void at_ask_open(uv_loop_t *loop, at_answer_cb answer);
void at_ask(void);
void at_ask_close(void);

#endif
