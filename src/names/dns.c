#include "names/dns.h"

#include <string.h>

#define RECORD   16 /* the size of an address in an answer */
#define CLASS_IN 1

/* In the third byte of a packet, and the fourth. */
#define IS_ANSWER     0x80
#define KIND          0x78 /* of question; 0 for all normal ones */
#define AUTHORITY     0x04 /* we are the one who knows */
#define WANTS_FORWARD 0x01
#define CAN_FORWARD   0x80

/**
 * Reads a number of two bytes.
 * @param p  where it is
 * @return   the number
 */
static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

/**
 * Writes a number of two bytes.
 * @param p  where to put it
 * @param v  the number
 */
static void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/**
 * Reads a name in a question.
 * @param packet  the packet
 * @param len     its length
 * @param out     set to the name
 * @return        where the name ends in the packet, or 0 if it is not valid
 */
static size_t read_name(const uint8_t *packet, size_t len, char out[256]) {
    size_t at = AT_DNS_HEADER, n = 0;
    while (at < len && packet[at]) {
        size_t label = packet[at++];
        if (label > 63 || at + label >= len || n + label + 2 > 255) {
            return 0;
        }
        if (n) {
            out[n++] = '.';
        }

        /* A name may have any byte in it, but none of ours has. */
        for (size_t i = 0; i < label; i++) {
            uint8_t c = packet[at++];
            c         = c >= 'A' && c <= 'Z' ? (uint8_t)(c + 'a' - 'A') : c;
            out[n++]  = c <= ' ' || c >= 127 || c == '.' ? '?' : (char)c;
        }
    }
    out[n] = '\0';
    return at < len ? at + 1 : 0;
}

/**
 * Reads a question.
 * @param packet  the packet
 * @param len     its length
 * @param q       set to the question
 * @return        nonzero if it is one that we understand
 */
int at_dns_read(const uint8_t *packet, size_t len, at_dns_question *q) {
    if (len < AT_DNS_HEADER || (packet[2] & (IS_ANSWER | KIND)) || get16(packet + 4) != 1) {
        return 0;
    }
    size_t end = read_name(packet, len, q->name);
    if (!end || end + 4 > len || get16(packet + end + 2) != CLASS_IN) {
        return 0;
    }
    q->type = get16(packet + end);
    q->end  = end + 4;
    return 1;
}

/**
 * Tells how many addresses fit in an answer.
 * @param q  the question
 * @return   how many
 */
size_t at_dns_room(const at_dns_question *q) {
    return (AT_DNS_ANSWER - q->end) / RECORD;
}

/**
 * Writes an answer.
 * @param out     set to the packet
 * @param packet  the one with the question
 * @param q       the question
 * @param code    an at_dns_code
 * @param ttl     for how many seconds the addresses may be remembered
 * @param ips     the addresses
 * @param n       how many, at most at_dns_room
 * @return        the length of the packet
 */
size_t at_dns_answer(uint8_t out[AT_DNS_ANSWER], const uint8_t *packet, const at_dns_question *q, int code, uint32_t ttl, const at_ipv4 *ips, size_t n) {
    memcpy(out, packet, q->end);
    out[2] = (uint8_t)(IS_ANSWER | AUTHORITY | (packet[2] & WANTS_FORWARD));
    out[3] = (uint8_t)(CAN_FORWARD | code);
    put16(out + 4, 1);
    put16(out + 6, (uint32_t)n);
    put16(out + 8, 0);
    put16(out + 10, 0);

    /* Each begins with the name, as a reference to the one in the question. */
    uint8_t *p = out + q->end;
    for (size_t i = 0; i < n; i++, p += RECORD) {
        put16(p, 0xc000 | AT_DNS_HEADER);
        put16(p + 2, AT_DNS_A);
        put16(p + 4, CLASS_IN);

        /* The time to live in two halves, then the address and its length. */
        put16(p + 6, ttl >> 16);
        put16(p + 8, ttl);
        put16(p + 10, 4);
        memcpy(p + 12, ips[i].bytes, 4);
    }
    return (size_t)(p - out);
}
