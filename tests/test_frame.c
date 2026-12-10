#include "check.h"
#include "net/frame.h"

#include <string.h>

typedef struct {
    int      count, stop_after;
    size_t   last_len;
    uint64_t last_id;
} seen;

static int on_frame(const at_frame *f, void *ctx) {
    seen *s = ctx;
    s->count++;
    s->last_len = f->len;
    s->last_id  = f->request_id;
    for (size_t i = 0; i < f->len; i++) {
        CHECK(f->data[i] == (uint8_t)(i * 7 + f->len));
    }
    return s->stop_after && s->count >= s->stop_after;
}

static size_t put(uint8_t *out, uint16_t type, uint64_t id, size_t len) {
    at_frame_write_header(out, type, id, len);
    for (size_t i = 0; i < len; i++) {
        out[AT_FRAME_HEADER + i] = (uint8_t)(i * 7 + len);
    }
    return AT_FRAME_HEADER + len;
}

int main(void) {
    /* The wire layout is fixed. */
    uint8_t h[AT_FRAME_HEADER];
    at_frame_write_header(h, 0x0102, 0x1112131415161718ull, 0x00040506);
    const uint8_t want[] = { 0, 4, 5, 6, 1, 2, 0, 0, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18 };
    CHECK(memcmp(h, want, sizeof want) == 0);

    /* Every chunk size gives the same frames, including empty ones. */
    static uint8_t stream[64 * 1024];
    const size_t   lens[] = { 0, 1, 15, 16, 17, 0, 0, 5000, 300, 20000, 3 };
    const int      nlens  = (int)(sizeof lens / sizeof *lens);
    size_t         n      = 0;
    for (int i = 0; i < nlens; i++) {
        n += put(stream + n, 0x100, (uint64_t)i, lens[i]);
    }
    for (size_t chunk = 1; chunk <= n; chunk = chunk < 70 ? chunk + 1 : chunk * 2) {
        at_parser p = { 0 };
        seen      s = { 0 };
        for (size_t i = 0; i < n; i += chunk) {
            CHECK(at_parser_feed(&p, stream + i, n - i < chunk ? n - i : chunk, on_frame, &s) == AT_PARSE_OK);
        }
        CHECK(s.count == nlens && s.last_id == (uint64_t)(nlens - 1) && s.last_len == 3);
        CHECK(p.len == 0);
        at_parser_free(&p);
    }

    /* The largest payload works, and memory follows the bytes received. */
    uint8_t *big = malloc(AT_FRAME_HEADER + AT_FRAME_MAX_PAYLOAD);
    CHECK(big);
    size_t    bn = put(big, 0x100, 9, AT_FRAME_MAX_PAYLOAD);
    at_parser p  = { 0 };
    seen      s  = { 0 };
    CHECK(at_parser_feed(&p, big, 100, on_frame, &s) == AT_PARSE_OK);
    CHECK(p.cap < 1024);
    CHECK(at_parser_feed(&p, big + 100, bn - 100, on_frame, &s) == AT_PARSE_OK);
    CHECK(s.count == 1 && s.last_len == AT_FRAME_MAX_PAYLOAD);
    CHECK(p.buf == NULL);
    free(big);

    /* Type 0 and oversized payloads are refused, whole or byte by byte. */
    for (size_t chunk = 1; chunk <= 16; chunk += 15) {
        for (int bad = 0; bad < 2; bad++) {
            at_frame_write_header(h, bad ? 0x100 : 0, 1, bad ? AT_FRAME_MAX_PAYLOAD + 1 : 0);
            at_parser q = { 0 };
            int       r = AT_PARSE_OK;
            for (size_t i = 0; i < sizeof h && r == AT_PARSE_OK; i += chunk) {
                r = at_parser_feed(&q, h + i, chunk, on_frame, &s);
            }
            CHECK(r == AT_PARSE_BAD);
            at_parser_free(&q);
        }
    }

    /* Stopping takes effect before the next frame. */
    seen st       = { 0 };
    st.stop_after = 2;
    at_parser q   = { 0 };
    CHECK(at_parser_feed(&q, stream, n, on_frame, &st) == AT_PARSE_STOPPED);
    CHECK(st.count == 2);
    at_parser_free(&q);

    puts("test_frame ok");
    return 0;
}
