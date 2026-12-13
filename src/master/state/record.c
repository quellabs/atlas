#include "master/state/record.h"

#include "core/util.h"

#include <string.h>

#define HEADER 15 /* u16 type | u64 num | u8 length of id | u32 length of data */

/**
 * Adds a record to a buffer.
 * @param out  the buffer
 * @param r    the record
 */
void at_record_write(at_buf *out, const at_record *r) {
    size_t  id = strlen(r->id);
    uint8_t h[HEADER];
    if (id > AT_RECORD_ID_MAX || r->len > UINT32_MAX) {
        at_die("a record is too large");
    }

    /* Big-endian: type, number, length of the ID, length of the data. */
    h[0] = (uint8_t)(r->type >> 8);
    h[1] = (uint8_t)r->type;
    for (int i = 0; i < 8; i++) {
        h[2 + i] = (uint8_t)(r->num >> (56 - 8 * i));
    }
    h[10] = (uint8_t)id;
    for (int i = 0; i < 4; i++) {
        h[11 + i] = (uint8_t)(r->len >> (24 - 8 * i));
    }

    at_buf_add(out, h, sizeof h);
    at_buf_add(out, r->id, id);
    at_buf_add(out, r->data, r->len);
}

/**
 * Reads a record.
 * @param data  where from; moved to after it
 * @param left  how many bytes there are; lowered
 * @param r     set to the record, whose data stays where it is
 * @param id    room for its ID
 * @return      nonzero, or 0 if this is not a record
 */
int at_record_read(const uint8_t **data, size_t *left, at_record *r, char id[AT_RECORD_ID_MAX + 1]) {
    const uint8_t *h = *data;
    if (*left < HEADER) {
        return 0;
    }

    memset(r, 0, sizeof *r);
    r->type = (uint16_t)(h[0] << 8 | h[1]);
    for (int i = 0; i < 8; i++) {
        r->num = r->num << 8 | h[2 + i];
    }
    for (int i = 0; i < 4; i++) {
        r->len = r->len << 8 | h[11 + i];
    }

    size_t idlen = h[10], total = HEADER + idlen + r->len;
    if (*left < total) {
        return 0;
    }

    memcpy(id, h + HEADER, idlen);
    id[idlen] = '\0';
    r->id     = id;
    r->data   = h + HEADER + idlen;
    *data += total;
    *left -= total;
    return 1;
}
