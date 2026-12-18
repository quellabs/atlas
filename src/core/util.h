/* Small helpers shared by the programs: logging, memory and parsing. */
#ifndef ATLAS_UTIL_H
#define ATLAS_UTIL_H

#include "atlas/msg.h"

#include <stddef.h>
#include <stdint.h>

struct yyjson_mut_doc;

#if defined(__MINGW32__)
#define AT_PRINTF(f, a) __attribute__((format(gnu_printf, f, a)))
#elif defined(__GNUC__)
#define AT_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define AT_PRINTF(f, a)
#endif

void                           at_log_as(const char *name);
void                           at_log(const char *fmt, ...) AT_PRINTF(1, 2);
__attribute__((noreturn)) void at_die(const char *fmt, ...) AT_PRINTF(1, 2);

__attribute__((noreturn)) void at_misuse(const char *help, const char *fmt, ...) AT_PRINTF(2, 3);
__attribute__((noreturn)) void at_bad_option(const char *help, const char *const *known, const char *option, const char *value);

void *at_xcalloc(size_t n, size_t size);
void *at_xrealloc(void *p, size_t size);

void at_buf_add(at_buf *b, const void *data, size_t len);
void at_buf_printf(at_buf *b, const char *format, ...) __attribute__((format(printf, 2, 3)));

uint32_t at_parse_cpu(const char *s);
uint64_t at_parse_memory(const char *s);
int      at_parse_port(const char *s, at_port *out);
int      at_parse_mount(const char *s, at_mount *out);
void     at_mounts_free(at_mount *mounts, uint32_t n);

void at_image_registry(const char *image, char out[AT_REGISTRY_MAX + 1]);

char *at_read_file(const char *path, size_t max, size_t *len);
int   at_replace_file(const char *path, const char *text, size_t len, int mode);
int   at_save_json(struct yyjson_mut_doc *doc, const char *path);

void at_to_hex(char *out, const uint8_t *data, size_t n);
void at_text_hash(const void *data, size_t len, char out[17]);
int  at_from_hex(uint8_t *out, size_t n, const char *hex);

uint64_t at_random64(void);

at_net *at_open_net(const char *tls_dir);

#endif
