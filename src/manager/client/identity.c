#include "manager/client/identity.h"

#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define FILE_MAX 4096

/**
 * Decides whether a master may lead a manager:
 * - its history must be whole: one instance for each generation, and the
 *   last one its own;
 * - the same instance counts if its generation is not lower;
 * - another instance counts only if its generation is higher, and its history
 *   has ours where our generation is.
 * @param have        what the manager accepted last; instance 0 if nothing
 * @param instance    the instance that the master leads
 * @param generation  its generation
 * @param history     the instances it came from, from generation 0, and itself
 * @param n           how many
 * @param why         set to the reason, if it is refused
 * @param size        room in why
 * @return            nonzero if it may
 */
int at_identity_check(const at_identity *have, uint64_t instance, uint64_t generation, const uint64_t *history, size_t n, char *why, size_t size) {
    unsigned long long ours = have->instance, its = instance;
    if (!instance || !n || n != generation + 1 || history[n - 1] != instance) {
        snprintf(why, size, "its history of instance %016llx does not hold together", its);
        return 0;
    }
    if (!ours) {
        return 1;
    }

    if (instance == have->instance && generation >= have->generation) {
        return 1;
    }
    if (instance == have->instance) {
        snprintf(why, size, "it tells an older generation of our instance %016llx", ours);
        return 0;
    }

    /* Another instance: one that a recovery made from ours. */
    if (generation > have->generation && history[have->generation] == have->instance) {
        return 1;
    }
    snprintf(why, size, "it leads instance %016llx, which does not follow ours, %016llx", its, ours);
    return 0;
}

/**
 * Reads an instance, which is written in hexadecimal.
 * @param v    the JSON value, or NULL
 * @param out  set to it, or 0 if there is none
 * @return     nonzero if it is valid
 */
static int read_instance(yyjson_val *v, uint64_t *out) {
    const char *s = yyjson_get_str(v);
    char       *end;
    *out = 0;
    if (!v) {
        return 1;
    }
    if (!s || strlen(s) != 16) {
        return 0;
    }

    *out = strtoull(s, &end, 16);
    return *end == '\0';
}

/**
 * Reads what a manager accepted last. Without the file it has accepted
 * nothing yet; an admin who removes it lets the manager go to another
 * instance.
 * @param out   set to it
 * @param path  the file, or NULL for none
 * @param why   set to what is wrong
 * @param size  room in why
 * @return      nonzero unless the file is there and not valid
 */
int at_identity_load(at_identity *out, const char *path, char *why, size_t size) {
    size_t len;
    char  *text = path ? at_read_file(path, FILE_MAX, &len) : NULL;
    memset(out, 0, sizeof *out);
    if (!text) {
        return 1;
    }

    yyjson_doc *doc  = yyjson_read(text, len, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *gen  = yyjson_obj_get(root, "generation");
    int         ok   = yyjson_is_obj(root) && read_instance(yyjson_obj_get(root, "instance"), &out->instance) && (!gen || yyjson_is_uint(gen));
    out->generation  = yyjson_get_uint(gen);

    yyjson_doc_free(doc);
    free(text);

    if (!ok) {
        snprintf(why, size, "%s is not valid: remove it to let this manager join any instance of the cluster", path);
    }
    return ok;
}

/**
 * Writes down what a manager has accepted.
 * @param in    the instance and generation
 * @param path  the file, or NULL to keep nothing
 * @return      nonzero on success
 */
int at_identity_save(const at_identity *in, const char *path) {
    char text[128];
    if (!path) {
        return 1;
    }
    int n = snprintf(text, sizeof text, "{\n  \"instance\": \"%016llx\",\n  \"generation\": %llu\n}\n", (unsigned long long)in->instance, (unsigned long long)in->generation);
    return at_replace_file(path, text, (size_t)n, 0600);
}
