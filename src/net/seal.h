/* Encrypts something that is stored, so that it is of no use without the key;
 * and notices if it was changed. */
#ifndef ATLAS_SEAL_H
#define ATLAS_SEAL_H

#include "atlas/msg.h"

#define AT_SEAL_KEY 32 /* bytes */

int at_seal_make_key(uint8_t key[AT_SEAL_KEY]);
int at_seal(const uint8_t key[AT_SEAL_KEY], const void *data, size_t len, at_buf *out);
int at_unseal(const uint8_t key[AT_SEAL_KEY], const uint8_t *data, size_t len, at_buf *out);

#endif
