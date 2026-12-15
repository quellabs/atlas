#include "upgrade/register.h"

#include "core/util.h"
#include "manager/lines.h"

#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* ---- writing ---- */

/**
 * Adds a program, as the bytes of its encoding in hexadecimal: the CA's
 * signature covers those, so that it arrives as it was signed.
 * @param doc      the JSON
 * @param o        where to add it
 * @param encoded  the program, encoded
 */
static void add_program(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_buf *encoded) {
    char *hex = at_xcalloc(1, 2 * encoded->len + 1);
    at_to_hex(hex, encoded->data, encoded->len);
    yyjson_mut_obj_add_strcpy(doc, o, "program", hex);
    free(hex);
}

/**
 * Registers a process: {"register": {"process", "program", "ready"}}.
 * @param out      the buffer
 * @param process  its number
 * @param p        the program that it runs
 * @param ready    whether it does its work
 */
void at_register_request(at_buf *out, const char *process, const at_program *p, int ready) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o       = at_line_begin("register", &doc);
    at_buf          encoded = { 0 };

    yyjson_mut_obj_add_str(doc, o, "process", process);
    if (at_encode_program(&encoded, p) == AT_OK) {
        add_program(doc, o, &encoded);
    }
    yyjson_mut_obj_add_bool(doc, o, "ready", ready != 0);
    at_line_end(out, doc);
    at_buf_free(&encoded);
}

/**
 * Asks for a piece of a program: {"piece": {"hash", "offset"}}. The answer is
 * the piece itself, in bytes.
 * @param out   the buffer
 * @param want  which piece
 */
void at_register_piece(at_buf *out, const at_piece *want) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("piece", &doc);
    char            hash[2 * AT_HASH + 1];
    at_to_hex(hash, want->hash, AT_HASH);
    yyjson_mut_obj_add_strcpy(doc, o, "hash", hash);
    yyjson_mut_obj_add_uint(doc, o, "offset", want->offset);
    at_line_end(out, doc);
}

/**
 * Says that a process does not take the program it was ordered to:
 * {"refused": {"process", "message"}}.
 * @param out      the buffer
 * @param process  its number
 * @param message  why not
 */
void at_register_refused(at_buf *out, const char *process, const char *message) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("refused", &doc);
    yyjson_mut_obj_add_str(doc, o, "process", process);
    yyjson_mut_obj_add_str(doc, o, "message", message);
    at_line_end(out, doc);
}

/**
 * Says that a process is registered: the first line of its stream.
 * @param out      the buffer
 * @param process  its number
 */
void at_register_registered(at_buf *out, const char *process) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("registered", &doc);
    yyjson_mut_obj_add_str(doc, o, "process", process);
    at_line_end(out, doc);
}

/**
 * Orders a process to upgrade: {"upgrade": {"program"}}.
 * @param out      the buffer
 * @param program  the program, encoded and signed
 */
void at_register_order(at_buf *out, const at_buf *program) {
    yyjson_mut_doc *doc;
    yyjson_mut_val *o = at_line_begin("upgrade", &doc);
    add_program(doc, o, program);
    at_line_end(out, doc);
}

/* ---- reading ---- */

/**
 * Checks the number of a process: 16 hexadecimal digits, in lower case.
 * @param s  the number, or NULL
 * @return   nonzero if it is valid
 */
int at_register_number(const char *s) {
    return s && strlen(s) == 16 && strspn(s, "0123456789abcdef") == 16;
}

/**
 * Reads the program of a registration or an order. Its signature points into
 * the encoding, which must be kept as long as the program.
 * @param o        the object with "program"
 * @param arena    where what it points to is kept
 * @param p        set to the program
 * @param encoded  an empty buffer, set to its encoding; to be freed
 * @return         nonzero if it is valid
 */
int at_register_program(yyjson_val *o, at_arena *arena, at_program *p, at_buf *encoded) {
    const char *hex = yyjson_get_str(yyjson_obj_get(o, "program"));
    size_t      n   = hex ? strlen(hex) / 2 : 0;
    if (!n || n > AT_MAX_DOCUMENT) {
        return 0;
    }

    uint8_t *bytes = at_xcalloc(1, n);
    int      ok    = at_from_hex(bytes, n, hex);
    at_buf_add(encoded, bytes, n);
    free(bytes);
    return ok && at_decode_program(arena, encoded->data, encoded->len, p) == AT_OK;
}

/**
 * Reads which piece a process asks for.
 * @param o     what follows "piece"
 * @param want  set to the hash and the offset
 * @return      nonzero if it is valid
 */
int at_register_want(yyjson_val *o, at_piece *want) {
    const char *hash   = yyjson_get_str(yyjson_obj_get(o, "hash"));
    yyjson_val *offset = yyjson_obj_get(o, "offset");
    memset(want, 0, sizeof *want);
    if (!hash || !yyjson_is_uint(offset) || yyjson_get_uint(offset) > UINT32_MAX) {
        return 0;
    }
    want->offset = (uint32_t)yyjson_get_uint(offset);
    return at_from_hex(want->hash, AT_HASH, hash);
}
