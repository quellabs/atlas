/* Questions and answers of DNS (RFC 1035), as far as we need them. Without the
 * network. */
#ifndef ATLAS_NAMES_DNS_H
#define ATLAS_NAMES_DNS_H

#include <stddef.h>
#include <stdint.h>

#define AT_DNS_HEADER 12
#define AT_DNS_ANSWER 512 /* the most that fits in one packet, unless agreed otherwise */

#define AT_DNS_A 1 /* the type that asks for IPv4 addresses */

typedef struct {
    uint8_t bytes[4];
} at_ipv4;

/* What became of a question. */
enum at_dns_code {
    AT_DNS_OK      = 0,
    AT_DNS_FAILED  = 2, /* "SERVFAIL": ask another server */
    AT_DNS_UNKNOWN = 3  /* "NXDOMAIN": there is no such name */
};

typedef struct {
    char     name[256]; /* in small letters, without a dot at the end */
    uint16_t type;
    size_t   end; /* of the question in the packet */
} at_dns_question;

int at_dns_read(const uint8_t *packet, size_t len, at_dns_question *q);

size_t at_dns_room(const at_dns_question *q);
size_t at_dns_answer(uint8_t out[AT_DNS_ANSWER], const uint8_t *packet, const at_dns_question *q, int code, uint32_t ttl, const at_ipv4 *ips, size_t n);

#endif
