#include "core/util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <uv.h>
#include <yyjson.h>

#ifdef _WIN32
#include <windows.h>
#endif

static const char *log_name; /* what to put before each line, or NULL */

/**
 * Sets the name under which lines are logged.
 * @param name  the name, which must stay
 */
void at_log_as(const char *name) {
    log_name = name;
}

/**
 * Writes a line with the time to stderr. All at once, since other programs may
 * write there too.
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

    char   line[4096];
    size_t max = sizeof line - 1; /* leaves room for the newline */
    size_t n   = (size_t)snprintf(line, max, "%s %s%s", when, log_name ? log_name : "", log_name ? ": " : "");
    int    len = vsnprintf(line + n, max - n, fmt, ap);
    if (len > 0) {
        n += (size_t)len < max - n ? (size_t)len : max - n - 1;
    }

    /* The line ends in a newline, also when it was cut short. */
    line[n++] = '\n';
    fwrite(line, 1, n, stderr);
    fflush(stderr);
}

/**
 * Logs a line, with the time, to stderr.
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
 * Tells a person what is wrong with the arguments, and exits.
 * @param help  the command that explains them
 * @param fmt   as for printf
 */
void at_misuse(const char *help, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\nTry: %s\n", help);
    exit(2);
}

/**
 * Tells a person what is wrong with an option, and exits.
 * @param help    the command that explains them
 * @param known   the options there are, with NULL at the end
 * @param option  the option
 * @param value   its value, or NULL if it has none
 */
void at_bad_option(const char *help, const char *const *known, const char *option, const char *value) {
    if (option[0] != '-') {
        at_misuse(help, "\"%s\" does not belong here", option);
    }
    for (; *known; known++) {
        if (strcmp(*known, option) == 0 && value) {
            at_misuse(help, "\"%s\" is not valid for %s", value, option);
        }
        if (strcmp(*known, option) == 0) {
            at_misuse(help, "%s needs a value", option);
        }
    }
    at_misuse(help, "there is no option %s", option);
}

/**
 * Allocates zeroed memory. Never returns NULL: the programs cannot continue
 * without memory.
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
 * @param s  the text
 * @return   bytes, or 0 if the text is not valid
 */
uint64_t at_parse_memory(const char *s) {
    char *end;
    if (*s < '0' || *s > '9') {
        return 0;
    }

    /* The unit after the number is a power of 1024. */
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

    /* Nothing may follow the unit, and the amount is at most 2^50 bytes. */
    if (*end || v > (1ull << 50 >> shift)) {
        return 0;
    }
    return (uint64_t)v << shift;
}

/**
 * Reads a port, such as "8080:80", "53:53/udp" or "8080:80/local".
 * @param s    the text, as HOST:CONTAINER, with /udp and /local if wanted
 * @param out  set to the port
 * @return     nonzero if the text is valid
 */
int at_parse_port(const char *s, at_port *out) {
    unsigned host = 0, container = 0;
    size_t   digits = strspn(s, "0123456789:");
    int      used   = 0;
    if (sscanf(s, "%5u:%5u%n", &host, &container, &used) != 2 || (size_t)used != digits) {
        return 0;
    }
    if (!host || !container || host > 65535 || container > 65535) {
        return 0;
    }

    memset(out, 0, sizeof *out);
    out->host      = (uint16_t)host;
    out->container = (uint16_t)container;
    s += digits;

    /* What may follow the numbers, in this order: a protocol, then /local. */
    if (strncmp(s, "/tcp", 4) == 0 || strncmp(s, "/udp", 4) == 0) {
        out->protocol = s[1] == 'u' ? AT_UDP : AT_TCP;
        s += 4;
    }
    if (strcmp(s, "/local") == 0) {
        out->local = 1;
        s += 6;
    }
    return *s == '\0';
}

/**
 * Copies part of a text.
 * @param s    where it starts
 * @param len  its length
 * @return     the copy, to be freed
 */
static char *copy_part(const char *s, size_t len) {
    return memcpy(at_xcalloc(1, len + 1), s, len);
}

/**
 * Reads a mount, such as "data:/app/storage" or "config:/etc/app:ro".
 * @param s    the text, as VOLUME:PATH[:ro]
 * @param out  set to the mount, to be freed, if the text is valid
 * @return     nonzero if the text is valid
 */
int at_parse_mount(const char *s, at_mount *out) {
    const char *path = strchr(s, ':');
    if (!path) {
        return 0;
    }
    size_t name = (size_t)(path++ - s), len = strcspn(path, ":");
    if ((path[len] && strcmp(path + len, ":ro") != 0) || *path != '/' || len < 2 || len > AT_PATH_MAX) {
        return 0;
    }

    char *volume = copy_part(s, name);
    if (!at_id_valid(volume)) {
        free(volume);
        return 0;
    }
    out->volume    = volume;
    out->path      = copy_part(path, len);
    out->read_only = path[len] != '\0';
    return 1;
}

/**
 * Frees mounts that were read from text.
 * @param mounts  the mounts, or NULL
 * @param n       how many
 */
void at_mounts_free(at_mount *mounts, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        free((char *)(uintptr_t)mounts[i].volume);
        free((char *)(uintptr_t)mounts[i].path);
    }
    free(mounts);
}

/**
 * Tells which registry an image comes from.
 * @param image  the image
 * @param out    set to the registry
 */
void at_image_registry(const char *image, char out[AT_REGISTRY_MAX + 1]) {
    size_t n = strcspn(image, "/");
    snprintf(out, AT_REGISTRY_MAX + 1, "%.*s", n > AT_REGISTRY_MAX ? 0 : (int)n, image);

    /* Without the name of a registry it is Docker Hub, which has two names. */
    if (!image[n] || !at_registry_valid(out) || strcmp(out, "index.docker.io") == 0) {
        snprintf(out, AT_REGISTRY_MAX + 1, "docker.io");
    }
}

/**
 * Reads a file, if it can be read and is not too large.
 * @param path  its path
 * @param max   the largest size allowed
 * @param len   set to its length
 * @return      its contents, to be freed, or NULL
 */
char *at_read_file(const char *path, size_t max, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }

    char *text = at_xcalloc(1, max + 1);
    *len       = fread(text, 1, max + 1, f);
    int failed = ferror(f);
    fclose(f);

    if (failed || *len > max) {
        free(text);
        return NULL;
    }
    return at_xrealloc(text, *len + 1);
}

/**
 * Makes a random number.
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
 * Adds text to a buffer, as printf writes it. No zero follows it.
 * @param b       the buffer
 * @param format  as for printf
 * @param ...     the values
 */
void at_buf_printf(at_buf *b, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (n <= 0) {
        return;
    }

    /* Room for the zero that vsnprintf writes, which is not counted. */
    char *text = at_xcalloc(1, (size_t)n + 1);
    va_start(args, format);
    vsnprintf(text, (size_t)n + 1, format, args);
    va_end(args);
    at_buf_add(b, text, (size_t)n);
    free(text);
}

/**
 * Creates the network of a program, or exits.
 * @param tls_dir  the directory with its certificates, or NULL
 * @return         the network
 */
at_net *at_open_net(const char *tls_dir) {
    at_net_options o = at_net_defaults();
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

/**
 * Writes bytes as hexadecimal digits.
 * @param out   set to the digits
 * @param data  the bytes
 * @param n     how many
 */
void at_to_hex(char *out, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        snprintf(out + 2 * i, 3, "%02x", data[i]);
    }
}

/**
 * Identifies a text, such as a document, so that a change is only made to the
 * one that someone was looking at: its FNV-1a hash, in 16 hexadecimal digits.
 * @param data  the text, or NULL for none
 * @param len   its length
 * @param out   set to the hash
 */
void at_text_hash(const void *data, size_t len, char out[17]) {
    const uint8_t *p    = data;
    uint64_t       hash = 14695981039346656037u;
    for (size_t i = 0; p && i < len; i++) {
        hash = (hash ^ p[i]) * 1099511628211u;
    }
    snprintf(out, 17, "%016llx", (unsigned long long)hash);
}

/**
 * Reads bytes from hexadecimal digits.
 * @param out  set to the bytes
 * @param n    how many there must be
 * @param hex  the digits
 * @return     nonzero if they are valid
 */
int at_from_hex(uint8_t *out, size_t n, const char *hex) {
    if (strlen(hex) != 2 * n || strspn(hex, "0123456789abcdefABCDEF") != 2 * n) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned byte;
        if (sscanf(hex + 2 * i, "%2x", &byte) != 1) {
            return 0;
        }
        out[i] = (uint8_t)byte;
    }
    return 1;
}

/**
 * Writes a new file, and waits until it is on disk.
 * @param path  the file
 * @param text  what to write
 * @param len   its length
 * @param mode  who can read it
 * @return      nonzero on success
 */
static int write_durably(const char *path, const char *text, size_t len, int mode) {
    uv_fs_t req;
    uv_file file = uv_fs_open(NULL, &req, path, UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_TRUNC, mode, NULL);
    uv_fs_req_cleanup(&req);
    if (file < 0) {
        return 0;
    }

    uv_buf_t all = uv_buf_init((char *)(uintptr_t)text, (unsigned)len);
    int      ok  = uv_fs_write(NULL, &req, file, &all, 1, 0, NULL) == (int)len;
    uv_fs_req_cleanup(&req);
    ok = ok && uv_fs_fsync(NULL, &req, file, NULL) == 0;
    uv_fs_req_cleanup(&req);
    ok = uv_fs_close(NULL, &req, file, NULL) == 0 && ok;
    uv_fs_req_cleanup(&req);
    return ok;
}

#ifdef _WIN32
/**
 * Renames a file over another, and waits until that is on disk. Windows
 * cannot flush a directory; this flag does the same for the rename.
 * @param from  the file
 * @param to    its new name
 * @return      nonzero on success
 */
static int rename_durably(const char *from, const char *to) {
    wchar_t wide_from[1024], wide_to[1024];
    int     ok = MultiByteToWideChar(CP_UTF8, 0, from, -1, wide_from, 1024) && MultiByteToWideChar(CP_UTF8, 0, to, -1, wide_to, 1024);
    return ok && MoveFileExW(wide_from, wide_to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
#else
/**
 * Renames a file over another, and waits until that is on disk: the rename is
 * a change of the directory, which is flushed too.
 * @param from  the file
 * @param to    its new name
 * @return      nonzero on success
 */
static int rename_durably(const char *from, const char *to) {
    uv_fs_t req;
    int     ok = uv_fs_rename(NULL, &req, from, to, NULL) == 0;
    uv_fs_req_cleanup(&req);

    /* The directory that holds the file: "/" for one at the root, "." for a
     * file without a directory. */
    char        dir[1024];
    const char *slash = strrchr(to, '/');
    snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - to) + (slash == to) : 1, slash ? to : ".");

    /* Flushing it makes the rename last. */
    uv_file file = ok ? uv_fs_open(NULL, &req, dir, UV_FS_O_RDONLY, 0, NULL) : -1;
    uv_fs_req_cleanup(&req);
    if (file >= 0) {
        ok = uv_fs_fsync(NULL, &req, file, NULL) == 0;
        uv_fs_req_cleanup(&req);
        uv_fs_close(NULL, &req, file, NULL);
        uv_fs_req_cleanup(&req);
    }
    return ok && file >= 0;
}
#endif

/**
 * Writes a file, in place of the one that was there, and waits until it is on
 * disk. Whoever reads it meanwhile sees either the old one or the new one, also
 * after a power cut.
 * @param path  the file
 * @param text  what to write
 * @param len   its length
 * @param mode  who can read it
 * @return      nonzero on success
 */
int at_replace_file(const char *path, const char *text, size_t len, int mode) {
    char fresh[2048];
    if (snprintf(fresh, sizeof fresh, "%s.new", path) >= (int)sizeof fresh) {
        return 0;
    }
    return write_durably(fresh, text, len, mode) && rename_durably(fresh, path);
}

/**
 * Writes a JSON document as a file that only its owner can read, in place of
 * the one that was there, as at_replace_file does.
 * @param doc   the document, which is freed
 * @param path  the file
 * @return      nonzero on success
 */
int at_save_json(struct yyjson_mut_doc *doc, const char *path) {
    size_t len  = 0;
    char  *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
    int    ok   = text && at_replace_file(path, text, len, 0600);
    free(text);
    yyjson_mut_doc_free(doc);
    return ok;
}
