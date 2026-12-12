/* Atlas programs as files: what they say about themselves, and who has signed
 * them. See docs/upgrade.md. */
#ifndef ATLAS_PROGRAM_H
#define ATLAS_PROGRAM_H

#include "atlas/msg.h"

#define AT_PROGRAM_MAX (128u * 1024u * 1024u) /* bytes */

/* A program, with room for its names. Not to be copied: info points into it. */
typedef struct {
    at_program info;
    char       release[AT_ID_MAX + 1], platform[AT_ID_MAX + 1];
} at_program_file;

void at_program_describe(at_program_file *p);
int  at_program_read(at_program_file *p, const char *path);
int  at_program_sign(at_program *p, const char *ca_dir, uint8_t signature[AT_MAX_SIGNATURE]);
int  at_program_signed(const at_program *p, const at_net *net);
int  at_ca_hash(const char *purpose, const at_buf *b, uint8_t hash[AT_HASH]);
int  at_ca_sign(const char *ca_dir, const uint8_t hash[AT_HASH], uint8_t signature[AT_MAX_SIGNATURE], size_t *len);
int  at_key_sign(const char *path, const uint8_t hash[AT_HASH], uint8_t signature[AT_MAX_SIGNATURE], size_t *len);

#endif
