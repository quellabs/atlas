/* What is written as JSON in several places: a task, and what a node has. */
#ifndef ATLAS_JSON_H
#define ATLAS_JSON_H

#include "atlas/msg.h"

struct yyjson_val;
struct yyjson_mut_doc;
struct yyjson_mut_val;

/* Where to read a task to. The kind and name are for errors: service "web". */
typedef struct {
    at_task    *task;
    const char *kind, *name;
    char       *error;
    size_t      size;
} at_task_reader;

#define AT_PORT_TEXT 32 /* "65535:65535/udp/local" */

int  at_task_read(const at_task_reader *r, struct yyjson_val *v, const char *const *others);
void at_task_release(at_task *t);
void at_task_write(struct yyjson_mut_doc *doc, struct yyjson_mut_val *o, const at_task *t);
void at_json_port_text(const at_port *p, char out[AT_PORT_TEXT]);

const char *at_node_status_word(int status);
const char *at_manager_status_word(int status);
int         at_manager_status_parse(const char *word);
void        at_json_add_offers(struct yyjson_mut_doc *doc, struct yyjson_mut_val *o, const at_node_info *n);

#endif
