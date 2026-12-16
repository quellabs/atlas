#include "services/edit.h"

#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* How the first line of a description that was changed on the page starts;
 * the page writes it (src/web/page.js), with the time after it. It is a
 * comment in the JSON, so that nothing else has to know of it. */
#define MARK "// Changed on the Atlas page at "

#define FLAGS (YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM)

/**
 * Reads a description.
 * @param text  the text
 * @param len   its length
 * @return      the JSON, or NULL
 */
static yyjson_doc *read_json(const char *text, size_t len) {
    return yyjson_read_opts((char *)(uintptr_t)text, len, FLAGS, NULL, NULL);
}

/* ---- noticing that it was changed ---- */

/**
 * Measures the first line of a text.
 * @param text  the text
 * @param len   its length
 * @return      the length of the line, without its end
 */
static size_t first_line(const char *text, size_t len) {
    size_t n = 0;
    while (n < len && text[n] != '\n' && text[n] != '\r') {
        n++;
    }
    return n;
}

/**
 * Prints how a service would change.
 * @param out   where to
 * @param name  its name
 * @param was   the service as it is now
 * @param is    the same in the file, or NULL
 */
static void print_change(FILE *out, const char *name, yyjson_val *was, yyjson_val *is) {
    if (!is) {
        fprintf(out, "  %s: it is not in the file, so it would be removed\n", name);
        return;
    }

    size_t      i, n;
    yyjson_val *key, *value;

    /* The fields that the file has otherwise, or not at all. */
    yyjson_obj_foreach(was, i, n, key, value) {
        yyjson_val *other = yyjson_obj_get(is, yyjson_get_str(key));
        if (other && yyjson_equals(value, other)) {
            continue;
        }
        char *now = yyjson_val_write(value, 0, NULL), *then = other ? yyjson_val_write(other, 0, NULL) : NULL;
        fprintf(out, "  %s: \"%s\" is %s now, and %s in the file\n", name, yyjson_get_str(key), now ? now : "something", then ? then : "missing");
        free(now);
        free(then);
    }

    /* The fields that only the file has. */
    yyjson_obj_foreach(is, i, n, key, value) {
        if (!yyjson_obj_get(was, yyjson_get_str(key))) {
            fprintf(out, "  %s: \"%s\" is only in the file\n", name, yyjson_get_str(key));
        }
    }
}

/**
 * Prints how the services would change.
 * @param out  where to
 * @param was  the services as they are now
 * @param is   the same in the file
 */
static void print_changes(FILE *out, yyjson_val *was, yyjson_val *is) {
    size_t      i, n;
    yyjson_val *key, *value;
    yyjson_obj_foreach(was, i, n, key, value) {
        yyjson_val *other = yyjson_obj_get(is, yyjson_get_str(key));
        if (!yyjson_equals(value, other)) {
            print_change(out, yyjson_get_str(key), value, other);
        }
    }

    /* The services that only the file has. */
    yyjson_obj_foreach(is, i, n, key, value) {
        if (!yyjson_obj_get(was, yyjson_get_str(key))) {
            fprintf(out, "  %s: it is only in the file, so it would be started\n", yyjson_get_str(key));
        }
    }
}

/**
 * Checks whether deploying a file would undo what someone has changed on the
 * web page, and prints what. It would not, if the file was made from what the
 * page has made of it.
 * @param out           where to
 * @param deployed      the description as it is now
 * @param deployed_len  its length
 * @param fresh         the file
 * @param fresh_len     its length
 * @return              nonzero if it would
 */
int at_edit_undone(FILE *out, const char *deployed, size_t deployed_len, const char *fresh, size_t fresh_len) {
    /* Only a description that was changed on the page can be undone, and a
     * file that was made from it starts with the same line. */
    size_t line = first_line(deployed, deployed_len);
    if (deployed_len < sizeof MARK - 1 || memcmp(deployed, MARK, sizeof MARK - 1) != 0) {
        return 0;
    }
    if (line == first_line(fresh, fresh_len) && memcmp(deployed, fresh, line) == 0) {
        return 0;
    }

    /* The first lines differ, so compare the services themselves. */
    yyjson_doc *a = read_json(deployed, deployed_len), *b = read_json(fresh, fresh_len);
    yyjson_val *was = yyjson_obj_get(yyjson_doc_get_root(a), "services"), *is = yyjson_obj_get(yyjson_doc_get_root(b), "services");
    int         undone = was && is && !yyjson_equals(was, is);
    if (undone) {
        fprintf(out, "Someone has changed the services on the web page. This file would undo that:\n");
        print_changes(out, was, is);
    }

    yyjson_doc_free(a);
    yyjson_doc_free(b);
    return undone;
}
