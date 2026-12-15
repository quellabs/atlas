/* What a supervisor or names manager and the leading master tell each other
 * so that the process is upgraded (docs/upgrade.md): JSON, on a path of the
 * masters' API of its own, which is not part of the manager API. Nothing here
 * does input or output.
 *
 * A process registers with its number and the program it runs, and the answer
 * is a stream of lines: "registered", heartbeats, and perhaps the order to
 * "upgrade". It fetches the new program in pieces, and says if it refuses it.
 * The number identifies the process only: it is not a manager's identity, and
 * has nothing to do with subscribing or with tasks. */
#ifndef ATLAS_REGISTER_H
#define ATLAS_REGISTER_H

#include "atlas/msg.h"

#define AT_REGISTER_PATH "/api/v1/upgrade"

struct yyjson_val;

/* From the process; each is the body of a request. */
void at_register_request(at_buf *out, const char *process, const at_program *p, int ready);
void at_register_piece(at_buf *out, const at_piece *want);
void at_register_refused(at_buf *out, const char *process, const char *message);

/* From the master; each is a line of the stream. */
void at_register_registered(at_buf *out, const char *process);
void at_register_order(at_buf *out, const at_buf *program);

/* Reading them. */
int at_register_number(const char *s);
int at_register_program(struct yyjson_val *o, at_arena *arena, at_program *p, at_buf *encoded);
int at_register_want(struct yyjson_val *o, at_piece *want);

#endif
