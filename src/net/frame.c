#include "net/frame.h"

#include <stdlib.h>
#include <string.h>

/* A buffer that grew past this for one large frame is released afterwards. */
#define KEEP_CAPACITY 4096u

static void put_be(uint8_t *p, uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; i--) {
        p[i] = (uint8_t)(v & 0xff);
        v >>= 8;
    }
}

static uint64_t get_be(const uint8_t *p, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v = (v << 8) | p[i];
    return v;
}

void at_frame_write_header(uint8_t out[AT_FRAME_HEADER], uint16_t type,
                           uint64_t request_id, size_t len) {
    put_be(out, len, 4);
    put_be(out + 4, type, 2);
    put_be(out + 6, 0, 2);
    put_be(out + 8, request_id, 8);
}

static size_t payload_len(const uint8_t *header) {
    return (size_t)get_be(header, 4);
}

static int header_valid(const at_parser *p, const uint8_t *header) {
    return payload_len(header) <= (p->max ? p->max : AT_FRAME_MAX_PAYLOAD) && get_be(header + 4, 2) != 0;
}

static int dispatch(const uint8_t *raw, at_parse_cb cb, void *ctx) {
    at_frame f;
    f.type = (uint16_t)get_be(raw + 4, 2);
    f.flags = (uint16_t)get_be(raw + 6, 2);
    f.request_id = get_be(raw + 8, 8);
    f.data = raw + AT_FRAME_HEADER;
    f.len = payload_len(raw);
    return cb(&f, ctx);
}

/* Grows with the bytes that actually arrive, so a peer cannot make us allocate
 * 1 MiB just by announcing it. */
static int reserve(at_parser *p, size_t want) {
    if (want <= p->cap) return 1;
    size_t cap = p->cap ? p->cap : 256;
    while (cap < want) cap *= 2;
    uint8_t *buf = realloc(p->buf, cap);
    if (!buf) return 0;
    p->buf = buf;
    p->cap = cap;
    return 1;
}

int at_parser_feed(at_parser *p, const uint8_t *data, size_t n, at_parse_cb cb, void *ctx) {
    while (n > 0) {
        /* Fast path: a whole frame is already in the input, so don't copy it. */
        if (p->len == 0 && n >= AT_FRAME_HEADER) {
            if (!header_valid(p, data)) return AT_PARSE_BAD;
            size_t total = AT_FRAME_HEADER + payload_len(data);
            if (n >= total) {
                if (dispatch(data, cb, ctx)) return AT_PARSE_STOPPED;
                data += total;
                n -= total;
                continue;
            }
        }

        /* Collect the header first, then the payload. */
        size_t need = AT_FRAME_HEADER;
        if (p->len >= AT_FRAME_HEADER) need += payload_len(p->buf);
        size_t take = need - p->len;
        if (take > n) take = n;
        if (!reserve(p, p->len + take)) return AT_PARSE_NOMEM;
        memcpy(p->buf + p->len, data, take);
        p->len += take;
        data += take;
        n -= take;
        if (p->len < need) continue;

        if (p->len == AT_FRAME_HEADER) {
            if (!header_valid(p, p->buf)) return AT_PARSE_BAD;
            if (payload_len(p->buf) > 0) continue;
        }

        if (dispatch(p->buf, cb, ctx)) return AT_PARSE_STOPPED;
        p->len = 0;
        if (p->cap > KEEP_CAPACITY) at_parser_free(p);
    }
    return AT_PARSE_OK;
}

void at_parser_free(at_parser *p) {
    free(p->buf);
    p->buf = NULL;
    p->len = p->cap = 0;
}
