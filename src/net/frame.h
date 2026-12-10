/* Framing: pure byte handling, no I/O.
 * Header, big-endian: u32 length | u16 type | u16 flags | u64 request_id */
#ifndef ATLAS_FRAME_H
#define ATLAS_FRAME_H

#include "atlas/net.h"

enum at_parse_result {
    AT_PARSE_OK,
    AT_PARSE_STOPPED, /* the callback returned nonzero */
    AT_PARSE_BAD,     /* invalid header */
    AT_PARSE_NOMEM
};

typedef struct {
    uint8_t *buf; /* holds at most one partial frame */
    size_t len;
    size_t cap;
    uint32_t max; /* largest payload accepted; 0 = AT_FRAME_MAX_PAYLOAD */
} at_parser;

typedef int (*at_parse_cb)(const at_frame *f, void *ctx);

void at_frame_write_header(uint8_t out[AT_FRAME_HEADER], uint16_t type,
                           uint64_t request_id, size_t len);

/* Calls cb for every complete frame. After anything but AT_PARSE_OK the parser
 * may only be freed. */
int at_parser_feed(at_parser *p, const uint8_t *data, size_t n, at_parse_cb cb, void *ctx);
void at_parser_free(at_parser *p);

#endif
