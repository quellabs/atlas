/* Talks to the Docker Engine API over its Unix socket or Windows named pipe. */
#ifndef ATLAS_DOCKER_H
#define ATLAS_DOCKER_H

#include <stddef.h>
#include <stdint.h>

#define AT_DOCKER_MS 60000 /* how long an ordinary request may take */

struct uv_loop_s;
typedef struct at_docker at_docker;

/* status is the HTTP status, or 0 if Docker could not be reached. The body is
 * NUL-terminated and valid only during the call. */
typedef void (*at_docker_cb)(int status, const char *body, size_t len, void *ctx);

at_docker *at_docker_create(struct uv_loop_s *loop, const char *path);
void       at_docker_close(at_docker *d);
void       at_docker_free(at_docker *d);

enum {
    AT_DOCKER_TAIL = 1
}; /* keep only the end of a long response */

void  at_docker_request(at_docker *d, const char *method, const char *path, const char *body,
                        uint32_t timeout_ms, int flags, at_docker_cb cb, void *ctx);
void  at_docker_pull(at_docker *d, const char *path, const char *login, uint32_t timeout_ms, at_docker_cb cb, void *ctx);
void  at_docker_error(int status, const char *body, size_t len, char *out, size_t size);
char *at_docker_encode(const char *s);

#endif
