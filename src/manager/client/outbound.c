#include "manager/client/outbound.h"

#include "core/json.h"
#include "core/util.h"

#include <stdlib.h>
#include <yyjson.h>

/**
 * Writes a call.
 * @param doc  the call, which is freed
 * @param out  set to it
 * @return     AT_OUTBOUND_CALL
 */
static int write_call(yyjson_mut_doc *doc, at_buf *out) {
    size_t len;
    char  *text = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    if (!text) {
        return AT_OUTBOUND_INVALID;
    }
    at_buf_add(out, text, len);
    free(text);
    return AT_OUTBOUND_CALL;
}

/**
 * Begins a call: an object with one key.
 * @param doc  set to the JSON
 * @return     its root
 */
static yyjson_mut_val *begin(yyjson_mut_doc **doc) {
    *doc                 = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(*doc);
    yyjson_mut_doc_set_root(*doc, root);
    return root;
}

/**
 * Writes the tasks of a claim, each with the node it goes to.
 * @param doc  the JSON
 * @param o    the claim
 * @param m    what is claimed
 */
static void write_tasks(yyjson_mut_doc *doc, yyjson_mut_val *o, const at_claim *m) {
    yyjson_mut_val *tasks = yyjson_mut_obj_add_arr(doc, o, "tasks");
    for (uint32_t i = 0; i < m->nplacements; i++) {
        const at_placement *p = &m->placements[i];
        yyjson_mut_val     *t = yyjson_mut_arr_add_obj(doc, tasks);
        yyjson_mut_obj_add_str(doc, t, "id", p->task.id);
        yyjson_mut_obj_add_str(doc, t, "node", p->node);

        if (p->task.group && *p->task.group) {
            yyjson_mut_obj_add_str(doc, t, "group", p->task.group);
        }
        at_task_write(doc, t, &p->task);
    }
}

/**
 * Writes a claim. Its ID is its number, which a claim that is sent again
 * keeps.
 * @param arena    holds what is decoded
 * @param message  the claim, an at_claim
 * @param out      set to the call
 * @return         an at_outbound_result
 */
static int write_claim(at_arena *arena, const at_buf *message, at_buf *out) {
    at_claim        m;
    yyjson_mut_doc *doc;
    if (at_decode_claim(arena, message->data, message->len, &m) != AT_OK) {
        return AT_OUTBOUND_INVALID;
    }

    yyjson_mut_val *root = begin(&doc);
    yyjson_mut_val *o    = yyjson_mut_obj_add_obj(doc, root, "claim");
    yyjson_mut_obj_add_uint(doc, o, "id", m.seq);
    write_tasks(doc, o, &m);

    /* Its conditions: groups that may have no task on a node. */
    yyjson_mut_val *unless = m.nconditions ? yyjson_mut_obj_add_arr(doc, o, "unless") : NULL;
    for (uint32_t i = 0; i < m.nconditions; i++) {
        yyjson_mut_val *c = yyjson_mut_arr_add_obj(doc, unless);
        yyjson_mut_obj_add_str(doc, c, "node", m.conditions[i].node);
        yyjson_mut_obj_add_str(doc, c, "group", m.conditions[i].group);
    }

    return write_call(doc, out);
}

/**
 * Writes a call for what one of the manager's tasks has written.
 * @param arena    holds what is decoded
 * @param message  the request, an at_log_request
 * @param out      set to the call
 * @return         an at_outbound_result
 */
static int write_log(at_arena *arena, const at_buf *message, at_buf *out) {
    at_log_request  m;
    yyjson_mut_doc *doc;
    if (at_decode_log_request(arena, message->data, message->len, &m) != AT_OK) {
        return AT_OUTBOUND_INVALID;
    }

    yyjson_mut_val *root = begin(&doc);
    yyjson_mut_val *o    = yyjson_mut_obj_add_obj(doc, root, "log");
    yyjson_mut_obj_add_strcpy(doc, o, "task", m.task.id);
    yyjson_mut_obj_add_uint(doc, o, "lines", m.lines);
    return write_call(doc, out);
}

/**
 * Writes a call to stop one of the manager's tasks, or to say that its end
 * has been seen.
 * @param arena    holds what is decoded
 * @param type     AT_MSG_TASK_STOP or AT_MSG_TASK_SEEN
 * @param message  the task, an at_task_ref
 * @param out      set to the call
 * @return         an at_outbound_result
 */
static int write_about_task(at_arena *arena, uint16_t type, const at_buf *message, at_buf *out) {
    at_task_ref     m;
    yyjson_mut_doc *doc;
    if (at_decode_task_ref(arena, message->data, message->len, &m) != AT_OK) {
        return AT_OUTBOUND_INVALID;
    }

    yyjson_mut_val *root = begin(&doc);
    yyjson_mut_obj_add_strcpy(doc, root, type == AT_MSG_TASK_STOP ? "stop" : "seen", m.id);
    return write_call(doc, out);
}

/**
 * Writes a call to store the manager's document, or what it says of itself.
 * @param arena    holds what is decoded
 * @param key      "document" or "status"
 * @param message  the text, an at_document
 * @param out      set to the call
 * @return         an at_outbound_result
 */
static int write_text(at_arena *arena, const char *key, const at_buf *message, at_buf *out) {
    at_document     m;
    yyjson_mut_doc *doc;
    if (at_decode_document(arena, message->data, message->len, &m) != AT_OK) {
        return AT_OUTBOUND_INVALID;
    }

    yyjson_mut_val *root = begin(&doc);
    yyjson_mut_obj_add_strncpy(doc, root, key, (const char *)m.data, m.len);
    return write_call(doc, out);
}

/**
 * Turns a message that a manager's session would have carried into a call to
 * a master's API.
 * @param type     the message type
 * @param message  the message
 * @param out      set to the call, if there is one
 * @return         an at_outbound_result
 */
int at_outbound_call(uint16_t type, const at_buf *message, at_buf *out) {
    at_arena arena  = { 0 };
    int      result = AT_OUTBOUND_INVALID;

    switch (type) {
    case AT_MSG_WATCH: /* the stream tells everything, from the start */
        result = AT_OUTBOUND_NONE;
        break;

    case AT_MSG_CLAIM:
        result = write_claim(&arena, message, out);
        break;

    case AT_MSG_TASK_STOP:
    case AT_MSG_TASK_SEEN:
        result = write_about_task(&arena, type, message, out);
        break;

    case AT_MSG_LOGS:
        result = write_log(&arena, message, out);
        break;

    case AT_MSG_DOCUMENT_SET:
        result = write_text(&arena, "document", message, out);
        break;

    case AT_MSG_STATUS_SET:
        result = write_text(&arena, "status", message, out);
        break;

    default:
        break;
    }
    at_arena_free(&arena);
    return result;
}
