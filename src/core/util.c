#include "core/util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <uv.h>

/**
 * Writes a line with the time to stderr.
 *
 * @param fmt  as for printf
 * @param ap   the values
 */
static void log_line(const char *fmt, va_list ap) {
    char             when[32];
    time_t           now = time(NULL);
    const struct tm *tm  = localtime(&now);
    if (!tm || !strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", tm)) {
        when[0] = 0;
    }
    fprintf(stderr, "%s ", when);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/**
 * Logs a line, with the time, to stderr.
 *
 * @param fmt  as for printf
 */
void at_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_line(fmt, ap);
    va_end(ap);
}

/**
 * Logs a line and exits with status 1.
 *
 * @param fmt  as for printf
 */
void at_die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_line(fmt, ap);
    va_end(ap);
    exit(1);
}

/**
 * Allocates zeroed memory. Never returns NULL: the programs cannot continue
 * without memory.
 *
 * @param n     number of items
 * @param size  bytes per item
 * @return      the memory
 */
void *at_xcalloc(size_t n, size_t size) {
    void *p = calloc(n, size);
    if (!p) {
        at_die("out of memory");
    }
    return p;
}

/**
 * Resizes memory. Never returns NULL.
 *
 * @param p     the memory, or NULL
 * @param size  the new size in bytes
 * @return      the memory
 */
void *at_xrealloc(void *p, size_t size) {
    p = realloc(p, size);
    if (!p) {
        at_die("out of memory");
    }
    return p;
}

/**
 * Reads a number of CPUs, such as "0.5".
 *
 * @param s  the text
 * @return   thousandths of a CPU, or 0 if the text is not valid
 */
uint32_t at_parse_cpu(const char *s) {
    char  *end;
    double v = strtod(s, &end);
    if (end == s || *end || !(v >= 0.001 && v <= 100000)) {
        return 0;
    }
    return (uint32_t)(v * 1000 + 0.5);
}

/**
 * Reads an amount of memory, such as "128m" (with k, m or g).
 *
 * @param s  the text
 * @return   bytes, or 0 if the text is not valid
 */
uint64_t at_parse_memory(const char *s) {
    char *end;
    if (*s < '0' || *s > '9') {
        return 0;
    }
    unsigned long long v     = strtoull(s, &end, 10);
    int                shift = 0;
    switch (*end) {
    case 'k':
    case 'K':
        shift = 10;
        end++;
        break;
    case 'm':
    case 'M':
        shift = 20;
        end++;
        break;
    case 'g':
    case 'G':
        shift = 30;
        end++;
        break;
    default:
        break;
    }
    if (*end || v > (1ull << 50 >> shift)) {
        return 0;
    }
    return (uint64_t)v << shift;
}

/**
 * Reads a port, such as "8080:80" or "53:53/udp".
 *
 * @param s    the text, as HOST:CONTAINER[/PROTOCOL]
 * @param out  set to the port
 * @return     nonzero if the text is valid
 */
int at_parse_port(const char *s, at_port *out) {
    unsigned host = 0, container = 0;
    char     protocol[4] = "tcp", extra;
    int      n           = sscanf(s, "%5u:%5u/%3s%c", &host, &container, protocol, &extra);
    int      udp         = strcmp(protocol, "udp") == 0;
    if (n < 2 || n > 3 || !host || !container || host > 65535 || container > 65535) {
        return 0;
    }
    if (!udp && strcmp(protocol, "tcp") != 0) {
        return 0;
    }
    /* "80:80x" and "80:80/" also scan as two numbers. */
    size_t digits = strspn(s, "0123456789:");
    if (n == 2 ? s[digits] != '\0' : s[digits] != '/') {
        return 0;
    }

    out->host      = (uint16_t)host;
    out->container = (uint16_t)container;
    out->protocol  = udp ? AT_UDP : AT_TCP;
    return 1;
}

/**
 * Makes a random number.
 *
 * @return  the number
 */
uint64_t at_random64(void) {
    uint64_t r = 0;
    if (uv_random(NULL, NULL, &r, sizeof r, 0, NULL) != 0) {
        at_die("no random numbers available");
    }
    return r;
}

/**
 * Adds bytes to a buffer. Unlike a message, it can become any size.
 *
 * @param b     the buffer
 * @param data  the bytes
 * @param len   how many
 */
void at_buf_add(at_buf *b, const void *data, size_t len) {
    if (b->len + len > b->cap) {
        b->cap  = (b->len + len) * 2;
        b->data = at_xrealloc(b->data, b->cap);
    }
    if (len) {
        memcpy(b->data + b->len, data, len);
    }
    b->len += len;
}

/**
 * Creates the network of a program, or exits.
 *
 * @param tls_dir  the directory with its certificates; NULL means the one in
 *                 ATLAS_TLS, if any
 * @return         the network
 */
at_net *at_open_net(const char *tls_dir) {
    at_net_options o = at_net_defaults();
    if (!tls_dir) {
        tls_dir = getenv("ATLAS_TLS");
    }
    if (tls_dir && *tls_dir) {
        char error[512];
        o.tls = at_tls_load(tls_dir, error, sizeof error);
        if (!o.tls) {
            at_die("%s: %s", tls_dir, error);
        }
    }

    at_net *net = at_net_create(&o);
    if (!net) {
        at_die("cannot create the event loop");
    }
    return net;
}
