#include "cli/ask.h"

#include "core/util.h"

#include <stdio.h>

static uv_async_t   typed; /* the person typed a line */
static uv_thread_t  reader;
static char         line[256];
static int          line_read; /* 0 at the end of the input */
static at_answer_cb answered;

/**
 * Reads one line, on a thread of its own.
 *
 * @param arg  not used
 */
static void read_line(void *arg) {
    (void)arg;
    line_read = fgets(line, sizeof line, stdin) != NULL;
    uv_async_send(&typed);
}

/**
 * Hands the line that was read to whoever asked, on the loop.
 *
 * @param a  the handle
 */
static void on_typed(uv_async_t *a) {
    (void)a;
    uv_thread_join(&reader);
    answered(line_read ? line : NULL);
}

/**
 * Gets ready to ask.
 *
 * @param loop    the loop
 * @param answer  called with each answer
 */
void at_ask_open(uv_loop_t *loop, at_answer_cb answer) {
    answered = answer;
    uv_async_init(loop, &typed, on_typed);
}

/**
 * Starts reading a line; what was printed is shown first.
 */
void at_ask(void) {
    fflush(stdout);
    if (uv_thread_create(&reader, read_line, NULL) != 0) {
        at_die("cannot read what is typed");
    }
}

/**
 * Stops asking. A line that is still being read is not waited for.
 */
void at_ask_close(void) {
    uv_close((uv_handle_t *)&typed, NULL);
}
