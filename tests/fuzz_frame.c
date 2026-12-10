/* Input: the first byte picks a chunk size, the rest is the stream. Parsing in
 * chunks must give exactly the same frames as parsing it all at once. */
#include "net/frame.h"

#include <stdlib.h>

typedef struct {
    uint64_t hash;
    size_t   frames;
} seen;

static int on_frame(const at_frame *f, void *ctx) {
    seen *s = ctx;
    if (f->len > AT_FRAME_MAX_PAYLOAD || f->type == 0) {
        abort();
    }
    s->frames++;
    s->hash = s->hash * 31 + f->type + f->request_id + f->flags + f->len;
    for (size_t i = 0; i < f->len; i++) {
        s->hash = s->hash * 31 + f->data[i];
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) {
        return 0;
    }
    size_t chunk = (size_t)data[0] + 1;
    data++;
    size--;

    at_parser a = { 0 }, b = { 0 };
    seen      sa = { 0 }, sb = { 0 };
    int       ra = at_parser_feed(&a, data, size, on_frame, &sa);
    int       rb = AT_PARSE_OK;
    for (size_t i = 0; i < size && rb == AT_PARSE_OK; i += chunk) {
        size_t n = size - i < chunk ? size - i : chunk;
        rb       = at_parser_feed(&b, data + i, n, on_frame, &sb);
    }
    if (ra != rb || sa.hash != sb.hash || sa.frames != sb.frames) {
        abort();
    }
    at_parser_free(&a);
    at_parser_free(&b);
    return 0;
}
