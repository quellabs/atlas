#include "check.h"
#include "core/util.h"
#include "upgrade/register.h"

#include <string.h>
#include <yyjson.h>

static const uint8_t signature[] = { 1, 2, 3, 4, 5 };

/* A program as a part of Atlas has it. */
static at_program program(void) {
    at_program p = { .release = "1.2.3", .platform = "linux-amd64", .made = 1700000000, .state = 1, .state_oldest = 1, .protocol = 1, .oldest = 1, .size = 600000, .signature = signature, .signature_len = sizeof signature };
    memset(p.hash, 0xab, AT_HASH);
    return p;
}

/* Reads the object that follows the one key of a line or request. */
static yyjson_val *object(yyjson_doc **doc, const at_buf *b, const char *key) {
    *doc = yyjson_read((const char *)b->data, b->len, 0);
    CHECK(*doc != NULL);
    CHECK(b->len && b->data[b->len - 1] == '\n');
    yyjson_val *root = yyjson_doc_get_root(*doc);
    CHECK(yyjson_obj_size(root) == 1);
    return yyjson_obj_get(root, key);
}

/* A registration carries the number and the program as it was signed. */
static void test_registration(void) {
    at_program  p = program(), back;
    at_buf      b = { 0 }, encoded = { 0 };
    at_arena    arena = { 0 };
    yyjson_doc *doc;
    at_register_request(&b, "0123456789abcdef", &p, 1);
    yyjson_val *v = object(&doc, &b, "register");

    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(v, "process")), "0123456789abcdef") == 0);
    CHECK(yyjson_get_bool(yyjson_obj_get(v, "ready")));
    CHECK(at_register_program(v, &arena, &back, &encoded));
    CHECK(strcmp(back.release, "1.2.3") == 0 && strcmp(back.platform, "linux-amd64") == 0);
    CHECK(memcmp(back.hash, p.hash, AT_HASH) == 0 && back.made == p.made && back.size == p.size);
    CHECK(back.signature_len == sizeof signature && memcmp(back.signature, signature, sizeof signature) == 0);

    yyjson_doc_free(doc);
    at_arena_free(&arena);
    at_buf_free(&encoded);
    at_buf_free(&b);
}

/* An order carries the same, and nothing else is a program. */
static void test_order(void) {
    at_program  p             = program(), back;
    at_buf      program_bytes = { 0 }, b = { 0 }, encoded = { 0 };
    at_arena    arena = { 0 };
    yyjson_doc *doc;
    CHECK(at_encode_program(&program_bytes, &p) == AT_OK);
    at_register_order(&b, &program_bytes);
    yyjson_val *v = object(&doc, &b, "upgrade");

    CHECK(at_register_program(v, &arena, &back, &encoded));
    CHECK(encoded.len == program_bytes.len && memcmp(encoded.data, program_bytes.data, encoded.len) == 0);
    yyjson_doc_free(doc);

    /* Not hexadecimal, cut short, or missing. */
    const char *wrong[] = { "{\"program\":\"zz\"}", "{\"program\":\"0102\"}", "{}", "{\"program\":12}" };
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        at_buf e = { 0 };
        doc      = yyjson_read(wrong[i], strlen(wrong[i]), 0);
        CHECK(!at_register_program(yyjson_doc_get_root(doc), &arena, &back, &e));
        at_buf_free(&e);
        yyjson_doc_free(doc);
    }

    at_arena_free(&arena);
    at_buf_free(&encoded);
    at_buf_free(&program_bytes);
    at_buf_free(&b);
}

/* Asking for a piece, and saying no. */
static void test_calls(void) {
    at_piece    want = { .offset = 262144 }, back;
    at_buf      b    = { 0 };
    yyjson_doc *doc;
    memset(want.hash, 0x5a, AT_HASH);
    at_register_piece(&b, &want);
    CHECK(at_register_want(object(&doc, &b, "piece"), &back));
    CHECK(back.offset == want.offset && memcmp(back.hash, want.hash, AT_HASH) == 0);
    yyjson_doc_free(doc);

    b.len = 0;
    at_register_refused(&b, "0123456789abcdef", "the new program is for another kind of machine");
    yyjson_val *v = object(&doc, &b, "refused");
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(v, "message")), "the new program is for another kind of machine") == 0);
    yyjson_doc_free(doc);

    /* An offset that does not fit, or a hash that is not one. */
    const char *wrong[] = { "{\"hash\":\"ab\",\"offset\":0}", "{\"offset\":0}", "{\"hash\":\"00\",\"offset\":-1}" };
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        doc = yyjson_read(wrong[i], strlen(wrong[i]), 0);
        CHECK(!at_register_want(yyjson_doc_get_root(doc), &back));
        yyjson_doc_free(doc);
    }
    at_buf_free(&b);
}

/* The number of a process. */
static void test_numbers(void) {
    at_buf      b = { 0 };
    yyjson_doc *doc;
    CHECK(at_register_number("0123456789abcdef"));
    CHECK(!at_register_number("0123456789ABCDEF"));
    CHECK(!at_register_number("0123456789abcde"));
    CHECK(!at_register_number("0123456789abcdefa"));
    CHECK(!at_register_number(NULL));

    at_register_registered(&b, "0123456789abcdef");
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(object(&doc, &b, "registered"), "process")), "0123456789abcdef") == 0);
    yyjson_doc_free(doc);
    at_buf_free(&b);
}

int main(void) {
    test_registration();
    test_order();
    test_calls();
    test_numbers();
    puts("test_register ok");
    return 0;
}
