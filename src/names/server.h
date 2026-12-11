/* The DNS server: gets questions, by UDP and TCP. It asks its host about those
 * that are about us, and passes on the others. */
#ifndef ATLAS_NAMES_SERVER_H
#define ATLAS_NAMES_SERVER_H

#include "names/dns.h"

#include <uv.h>

#define AT_DNS_FORWARD_MAX 4

typedef struct {
    uv_loop_t         *loop;
    struct sockaddr_in listen;
    struct sockaddr_in forward[AT_DNS_FORWARD_MAX]; /* who knows all other names */
    size_t             nforward;

    /* Tells whether someone may ask us things. */
    int (*allowed)(const uint8_t ip[4]);
    /* Writes the answer to a question. Returns its length, or 0 if it is to be
     * passed on. */
    size_t (*answer)(uint8_t out[AT_DNS_ANSWER], const uint8_t *packet, const at_dns_question *q);
} at_dns_host;

/* There can be one. Once it has been stopped, the loop has to run until its
 * handles are closed. */
int  at_dns_start(const at_dns_host *host);
void at_dns_stop(void);

#endif
