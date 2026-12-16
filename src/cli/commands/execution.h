/* What atlas execute decides, apart from talking to the masters, so that it can
 * be tested: its options, the task that it runs, where it runs or why it cannot,
 * which answers to its claim are worth trying again, and its exit status. */
#ifndef ATLAS_EXECUTION_H
#define ATLAS_EXECUTION_H

#include "core/view.h"

#define AT_EXECUTION_TRIES 5 /* claims of one task, when the view was out of date */

typedef struct {
    const char *image;
    const char *command; /* run by /bin/sh -c; NULL: the image's own */
    at_mount    mounts[AT_MAX_MOUNTS];
    uint32_t    nmounts;
} at_execution_options;

int         at_execution_parse(int argc, char **argv, at_execution_options *o, char *why, size_t size);
void        at_execution_free(at_execution_options *o);
void        at_execution_task(at_execution_options *o, const char *id, const char *args[3], at_task *out);
void        at_execution_new_id(char out[AT_ID_MAX + 1]);
const char *at_execution_choose(const at_view *v, const at_task *t);
void        at_execution_why_not(const at_view *v, const at_task *t, char *out, size_t size);
int         at_execution_retry(int code);
int         at_execution_status(const at_task_status *s);

#endif
