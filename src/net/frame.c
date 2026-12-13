#include "net/frame.h"

#include <stdlib.h>
#include <string.h>

/* A buffer that grew past this for one large frame is released afterwards. */
#define KEEP_CAPACITY 4096u

/**
 * Writes an integer, big-endian.
 * @param p      where to
 * @param v      the value
 * @param bytes  its size
 */
static void put_be(uint8_t *p, uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; i--) {
        p[i] = (uint8_t)(v & 0xff);
        v >>= 8;
    }
}

/**
 * Reads an integer, big-endian.
 * @param p      where from
 * @param bytes  its size
 * @return       the value
 */
static uint64_t get_be(const uint8_t *p, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

/**
 * Writes a frame's header.
 * @param out         where to
 * @param type        the frame type
 * @param request_id  the request ID
 * @param len         length of the payload
 */
void at_frame_write_header(uint8_t out[AT_FRAME_HEADER], uint16_t type,
                           uint64_t request_id, size_t len) {
    put_be(out, len, 4);
    put_be(out + 4, type, 2);
    put_be(out + 6, 0, 2);
    put_be(out + 8, request_id, 8);
}

/**
 * Reads the length of the payload from a header.
 * @param header  the 16 bytes of the header
 * @return        the length
 */
static size_t payload_len(const uint8_t *header) {
    return (size_t)get_be(header, 4);
}

/**
 * Checks a header.
 * @param p       the parser
 * @param header  the 16 bytes of the header
 * @return        nonzero if it is valid
 */
static int header_valid(const at_parser *p, const uint8_t *header) {
    return payload_len(header) <= (p->max ? p->max : AT_FRAME_MAX_PAYLOAD) && get_be(header + 4, 2) != 0;
}

/**
 * Passes a complete frame on.
 * @param raw  the header and payload
 * @param cb   called with the frame
 * @param ctx  passed to cb
 * @return     what cb returned
 */
static int dispatch(const uint8_t *raw, at_parse_cb cb, void *ctx) {
    at_frame f;
    f.type       = (uint16_t)get_be(raw + 4, 2);
    f.flags      = (uint16_t)get_be(raw + 6, 2);
    f.request_id = get_be(raw + 8, 8);
    f.data       = raw + AT_FRAME_HEADER;
    f.len        = payload_len(raw);
    return cb(&f, ctx);
}

/**
 * Makes room in the buffer. It grows with the bytes that actually arrive, so
 * a peer cannot make us allocate 1 MiB just by announcing it.
 * @param p     the parser
 * @param want  bytes needed in all
 * @return      0 if out of memory
 */
static int reserve(at_parser *p, size_t want) {
    if (want <= p->cap) {
        return 1;
    }

    size_t cap = p->cap ? p->cap : 256;
    while (cap < want) {
        cap *= 2;
    }

    uint8_t *buf = realloc(p->buf, cap);
    if (!buf) {
        return 0;
    }
    p->buf = buf;
    p->cap = cap;
    return 1;
}

/**
 * Copies into the buffer as many bytes as the frame being collected still
 * needs, or as there are.
 * @param p     the parser
 * @param data  the bytes; moved past those taken
 * @param n     how many; less those taken
 * @param need  bytes the buffer must hold in all
 * @return      0 if out of memory
 */
static int collect(at_parser *p, const uint8_t **data, size_t *n, size_t need) {
    size_t take = need - p->len;
    if (take > *n) {
        take = *n;
    }
    if (!reserve(p, p->len + take)) {
        return 0;
    }

    memcpy(p->buf + p->len, *data, take);
    p->len += take;
    *data += take;
    *n -= take;
    return 1;
}

/**
 * Passes on the frame that the buffer holds, and empties it.
 * @param p    the parser
 * @param cb   called with the frame
 * @param ctx  passed to cb
 * @return     AT_PARSE_STOPPED if cb returned nonzero, else AT_PARSE_OK
 */
static int finish(at_parser *p, at_parse_cb cb, void *ctx) {
    if (dispatch(p->buf, cb, ctx)) {
        return AT_PARSE_STOPPED;
    }
    p->len = 0;
    if (p->cap > KEEP_CAPACITY) {
        at_parser_free(p);
    }
    return AT_PARSE_OK;
}

/**
 * Takes in received bytes, and calls cb for every frame they complete. After
 * anything but AT_PARSE_OK the parser may only be freed.
 * @param p     the parser
 * @param data  the bytes
 * @param n     how many
 * @param cb    called with the frame
 * @param ctx   passed to cb
 * @return      an at_parse_result
 */
int at_parser_feed(at_parser *p, const uint8_t *data, size_t n, at_parse_cb cb, void *ctx) {
    while (n > 0) {
        /* Fast path: a whole frame is already in the input, so don't copy it. */
        if (p->len == 0 && n >= AT_FRAME_HEADER) {
            if (!header_valid(p, data)) {
                return AT_PARSE_BAD;
            }

            size_t total = AT_FRAME_HEADER + payload_len(data);
            if (n >= total) {
                if (dispatch(data, cb, ctx)) {
                    return AT_PARSE_STOPPED;
                }
                data += total;
                n -= total;
                continue;
            }
        }

        /* Collect the header first, then the payload. */
        size_t need = AT_FRAME_HEADER;
        if (p->len >= AT_FRAME_HEADER) {
            need += payload_len(p->buf);
        }
        if (!collect(p, &data, &n, need)) {
            return AT_PARSE_NOMEM;
        }
        if (p->len < need) {
            continue;
        }

        /* A header that has just come in is checked, and waits for its
         * payload if it has one. */
        if (p->len == AT_FRAME_HEADER) {
            if (!header_valid(p, p->buf)) {
                return AT_PARSE_BAD;
            }
            if (payload_len(p->buf) > 0) {
                continue;
            }
        }

        if (finish(p, cb, ctx) != AT_PARSE_OK) {
            return AT_PARSE_STOPPED;
        }
    }
    return AT_PARSE_OK;
}

/**
 * Frees the parser's buffer.
 * @param p  the parser
 */
void at_parser_free(at_parser *p) {
    free(p->buf);
    p->buf = NULL;
    p->len = p->cap = 0;
}
