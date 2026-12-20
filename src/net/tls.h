/* One end of a TLS connection, without the network: bytes go in and come out.
 * Used by the transport. */
#ifndef ATLAS_NET_TLS_H
#define ATLAS_NET_TLS_H

#include "atlas/tls.h"

#include <stdint.h>

#define AT_TLS_END  (-1) /* the other end closed the connection properly */
#define AT_TLS_FAIL (-2) /* see at_tls_error */

typedef struct at_tls_session at_tls_session;

struct mbedtls_x509_crt;

at_tls *at_tls_load_page(const char *dir, const char *const *names, size_t n);
size_t  at_tls_ip_of(const char *name, unsigned char out[16]);
at_tls *at_tls_load_public(char *error, size_t size);
int     at_tls_cluster_of(const struct mbedtls_x509_crt *cert, char *out, size_t size);

/* Who signed something, as their certificate says. */
typedef struct {
    char     role[AT_TLS_NAME_MAX + 1], id[AT_TLS_NAME_MAX + 1];
    uint64_t made, expires; /* seconds since 1970 */
} at_signer;

int at_tls_signed(at_tls *t, const uint8_t hash[32], const uint8_t *signature, size_t len);
int at_tls_check_signer(at_tls *t, const uint8_t *der, size_t len, const uint8_t hash[32], const uint8_t *signature, size_t sig_len, at_signer *who);
int at_tls_signer_valid(const at_signer *who, uint64_t now);
int at_tls_check_cert(at_tls *t, const uint8_t *der, size_t len, at_signer *who);

at_tls_session *at_tls_open(at_tls *t, int server);
at_tls_session *at_tls_open_to(at_tls *t, const char *name);
void            at_tls_close(at_tls_session *s);

void     at_tls_feed(at_tls_session *s, const uint8_t *data, size_t n);
int      at_tls_handshake(at_tls_session *s);
int      at_tls_read(at_tls_session *s, uint8_t *buf, size_t size);
int      at_tls_write(at_tls_session *s, const uint8_t *data, size_t n);
uint8_t *at_tls_take(at_tls_session *s, size_t *n);

const char *at_tls_error(const at_tls_session *s);
const char *at_tls_peer_role(const at_tls_session *s);
const char *at_tls_peer_id(const at_tls_session *s);
uint64_t    at_tls_peer_made(const at_tls_session *s);

#endif
