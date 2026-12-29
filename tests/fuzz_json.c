/* Input: the first byte, 0, 1 or 2, picks what the rest is: a call of the manager API, a
 * description of services, or what a process says so that it is upgraded.
 * The fuzzer starts from the examples in fuzz_json/, valid and not.
 * What is not valid must be refused with a reason. What is valid must keep to
 * the limits, and must be the same when Atlas writes it and reads that. */
#include "core/json.h"
#include "core/util.h"
#include "manager/lines.h"
#include "services/spec.h"
#include "upgrade/register.h"

#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define CHECK(ok)    \
    do {             \
        if (!(ok)) { \
            abort(); \
        }            \
    } while (0)

/* What Atlas sends is one line of JSON, in plain ASCII, whatever is in it. */
static void check_line(at_buf *b) {
    CHECK(b->len > 1 && b->data[b->len - 1] == '\n');
    for (size_t i = 0; i + 1 < b->len; i++) {
        CHECK(b->data[i] >= ' ' && b->data[i] < 128);
    }
    yyjson_doc *doc = yyjson_read((const char *)b->data, b->len, 0);
    CHECK(yyjson_obj_size(yyjson_doc_get_root(doc)) == 1);
    yyjson_doc_free(doc);
    at_buf_free(b);
}

/* ---- tasks and claims ---- */

/* Writes a claim of one task as the supervisor does, and reads it as a master
 * does: it must still be the same. */
static void check_task(const at_task *t, const char *node) {
    at_placement    p    = { node, *t };
    at_claim        was  = { 0, &p, NULL, 1, 0 };
    at_buf          line = { 0 }, a = { 0 }, b = { 0 };
    yyjson_mut_doc *doc;
    yyjson_mut_val *claim = at_line_begin("claim", &doc);
    if (!p.task.id) {
        p.task.id = "copy"; /* a service has none */
    }

    yyjson_mut_obj_add_uint(doc, claim, "id", 1);
    yyjson_mut_val *task = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_add_arr(doc, claim, "tasks"));
    yyjson_mut_obj_add_str(doc, task, "id", p.task.id);
    yyjson_mut_obj_add_str(doc, task, "node", node);
    if (*t->group) {
        yyjson_mut_obj_add_str(doc, task, "group", t->group);
    }
    at_task_write(doc, task, t);
    at_line_end(&line, doc);

    at_ask again;
    CHECK(at_ask_parse(&again, (const char *)line.data, line.len));
    CHECK(at_encode_claim(&a, &was) == AT_OK && at_encode_claim(&b, &again.claim) == AT_OK);
    CHECK(a.len == b.len && !memcmp(a.data, b.data, a.len));
    at_ask_free(&again);
    at_buf_free(&line);
    at_buf_free(&a);
    at_buf_free(&b);
}

static void check_claim(const at_ask *a) {
    CHECK(a->id && a->claim.nplacements && a->claim.nplacements <= AT_MAX_PLACEMENTS && a->claim.nconditions <= AT_MAX_CONDITIONS);
    for (uint32_t i = 0; i < a->claim.nplacements; i++) {
        const at_placement *p = &a->claim.placements[i];
        CHECK(at_id_valid(p->node) && at_id_valid(p->task.id) && (!*p->task.group || at_id_valid(p->task.group)));
        check_task(&p->task, p->node);
    }
    for (uint32_t i = 0; i < a->claim.nconditions; i++) {
        CHECK(at_id_valid(a->claim.conditions[i].node) && at_id_valid(a->claim.conditions[i].group));
    }

    /* The answer has the claim's ID in it, as the manager wrote it. */
    at_buf b = { 0 };
    at_line_claim(&b, a->id, "no_room", a->claim.placements[0].task.id, "");
    check_line(&b);
}

static void call(const char *text, size_t len) {
    at_ask a;
    at_buf b  = { 0 };
    int    ok = at_ask_parse(&a, text, len);
    CHECK(ok == !*a.error);

    /* The reason may have part of the text in it. */
    if (!ok) {
        at_line_error(&b, "invalid", a.error, NULL);
        check_line(&b);
    } else if (a.kind == AT_ASK_CLAIM) {
        check_claim(&a);
    } else if (a.kind == AT_ASK_DOCUMENT || a.kind == AT_ASK_STATUS) {
        CHECK(a.text && a.len <= (a.kind == AT_ASK_STATUS ? AT_MAX_STATUS : AT_MAX_DOCUMENT));
    } else {
        CHECK(at_id_valid(a.text) && (a.kind != AT_ASK_LOG || (a.lines && a.lines <= AT_MAX_LOG_LINES)));
    }
    at_ask_free(&a);
}

/* ---- services ---- */

static void describe(const char *text, size_t len) {
    static const char        *attributes[] = { "disk=ssd", "rack=a" };
    static const at_node_info node         = {
        1, "node-1", AT_NODE_UP, "linux", "amd64", { 4000, 1000 },
             { 0,    0    },
             NULL, 0, NULL, 0, "10.0.0.1", attributes, 2
    };

    at_services s;
    char        error[256] = "";
    if (!at_services_parse(&s, text, len, error, sizeof error)) {
        CHECK(*error && strnlen(error, sizeof error) < sizeof error);
        return;
    }

    CHECK(s.n <= AT_SERVICES_MAX);
    for (size_t i = 0; i < s.n; i++) {
        const at_service *one = &s.items[i];
        CHECK(at_services_find(&s, one->task.group) == one);
        CHECK(one->count <= AT_COPIES_MAX && one->nconstraints <= AT_CONSTRAINTS_MAX && strlen(one->hash) == AT_HASH_LEN);
        at_services_allows(one, &node);
        check_task(&one->task, "node-1");
    }
    at_services_free(&s);
}

/* ---- upgrades ---- */

/* A program that a process registers with. */
static void check_program(yyjson_val *o) {
    at_arena   arena   = { 0 };
    at_buf     encoded = { 0 }, line = { 0 }, again = { 0 };
    at_program p;
    if (at_register_program(o, &arena, &p, &encoded)) {
        at_register_request(&line, "0123456789abcdef", &p, 1);
        yyjson_doc *doc = yyjson_read((const char *)line.data, line.len, 0);
        CHECK(at_register_program(yyjson_obj_get(yyjson_doc_get_root(doc), "register"), &arena, &p, &again));
        CHECK(again.len == encoded.len && !memcmp(again.data, encoded.data, again.len));
        yyjson_doc_free(doc);
        check_line(&line);
    }
    at_buf_free(&encoded);
    at_buf_free(&again);
    at_arena_free(&arena);
}

static void registration(const char *text, size_t len) {
    yyjson_doc *doc    = yyjson_read(text, len, 0);
    yyjson_val *root   = yyjson_doc_get_root(doc);
    const char *number = yyjson_get_str(yyjson_obj_get(root, "process"));
    CHECK(!at_register_number(number) || strlen(number) == 16);
    check_program(root);

    /* Which piece of a program it wants. */
    at_piece want, same;
    if (at_register_want(root, &want)) {
        CHECK(want.offset == yyjson_get_uint(yyjson_obj_get(root, "offset")));
        at_buf line = { 0 };
        at_register_piece(&line, &want);
        yyjson_doc *again = yyjson_read((const char *)line.data, line.len, 0);
        CHECK(at_register_want(yyjson_obj_get(yyjson_doc_get_root(again), "piece"), &same));
        CHECK(same.offset == want.offset && !memcmp(same.hash, want.hash, AT_HASH));
        yyjson_doc_free(again);
        check_line(&line);
    }
    yyjson_doc_free(doc);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static void (*const readers[])(const char *text, size_t len) = { call, describe, registration };
    if (size < 1) {
        return 0;
    }

    /* A copy of exactly this size, so that reading past its end shows; a body
     * that the web server hands on has a '\0' there. */
    char *text = at_xcalloc(1, size);
    memcpy(text, data + 1, size - 1);
    readers[data[0] % 3](text, size - 1);
    free(text);
    return 0;
}
