/* A change to the cluster state, and its form as bytes. */
#ifndef ATLAS_RECORD_H
#define ATLAS_RECORD_H

#include "atlas/msg.h"

#define AT_RECORD_ID_MAX 255

typedef struct {
    uint16_t       type;
    uint64_t       num;
    const char    *id; /* at most AT_RECORD_ID_MAX bytes */
    const uint8_t *data;
    size_t         len;
} at_record;

void at_record_write(at_buf *out, const at_record *r);
int  at_record_read(const uint8_t **data, size_t *left, at_record *r, char id[AT_RECORD_ID_MAX + 1]);

#endif
