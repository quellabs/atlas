#include "cli/config.h"

#include "cli/files.h"
#include "core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define CONFIG_MAX (64u * 1024u)

enum kind {
    TEXT,   /* text or a number */
    FOLDER, /* text: a path, as seen from the file */
    SWITCH, /* true or false */
    LIST,   /* of text */
    PAIRS   /* an object of text */
};

static const struct {
    const char *key, *option;
    const char *parts; /* their first letters */
    enum kind   kind;
} keys[] = {
    { "name",       "--name",       "ma",  TEXT   },
    { "id",         "--id",         "s",   TEXT   },
    { "cluster",    "--cluster",    "mas", TEXT   },
    { "tls",        "--tls",        "mas", FOLDER },
    { "masters",    "--master",     "as",  LIST   },
    { "listen",     "--listen",     "m",   TEXT   },
    { "address",    "--address",    "m",   TEXT   },
    { "journal",    "--journal",    "m",   TEXT   },
    { "lost_after", "--lost-after", "m",   TEXT   },
    { "docker",     "--docker",     "a",   TEXT   },
    { "cpu",        "--cpu",        "a",   TEXT   },
    { "memory",     "--memory",     "a",   TEXT   },
    { "volumes",    "--volume",     "a",   PAIRS  },
    { "keep",       "--keep",       "a",   TEXT   },
    { "standby",    "--standby",    "s",   SWITCH },
};

/* ---- from keys to options ---- */

/**
 * Adds an argument.
 *
 * @param c  the arguments
 * @param s  the argument, which is copied
 */
static void add(at_config *c, const char *s) {
    c->args       = at_xrealloc(c->args, ((size_t)c->n + 2) * sizeof *c->args);
    c->args[c->n] = at_xcalloc(1, strlen(s) + 1);
    strcpy(c->args[c->n++], s);
    c->args[c->n] = NULL;
}

/**
 * Adds an option with a path.
 *
 * @param c       the arguments
 * @param option  the option
 * @param dir     the directory of the file, or ""
 * @param path    the path
 */
static void add_path(at_config *c, const char *option, const char *dir, const char *path) {
    char *full = !*dir || at_path_absolute(path) ? NULL : at_path_join(dir, path);
    add(c, option);
    add(c, full ? full : path);
    free(full);
}

/**
 * Adds an option once for everything in a list or an object.
 *
 * @param c       the arguments
 * @param option  the option
 * @param v       the JSON array or object
 * @return        nonzero if it is valid
 */
static int add_many(at_config *c, const char *option, yyjson_val *v) {
    size_t      i, n;
    yyjson_val *key, *item;
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item)) {
            return 0;
        }
        add(c, option);
        add(c, yyjson_get_str(item));
    }

    yyjson_obj_foreach(v, i, n, key, item) {
        if (!yyjson_is_str(item)) {
            return 0;
        }
        size_t size = yyjson_get_len(key) + yyjson_get_len(item) + 2;
        char  *pair = at_xcalloc(1, size);
        snprintf(pair, size, "%s=%s", yyjson_get_str(key), yyjson_get_str(item));
        add(c, option);
        add(c, pair);
        free(pair);
    }
    return 1;
}

/**
 * Adds an option with text or a number.
 *
 * @param c       the arguments
 * @param option  the option
 * @param v       the JSON value
 * @return        nonzero if it is valid
 */
static int add_text(at_config *c, const char *option, yyjson_val *v) {
    char        number[32];
    const char *text = yyjson_get_str(v);
    if (yyjson_is_num(v)) {
        snprintf(number, sizeof number, "%.10g", yyjson_get_num(v));
        text = number;
    }

    if (text) {
        add(c, option);
        add(c, text);
    }
    return text != NULL;
}

/**
 * Adds the option for one key.
 *
 * @param c       the arguments
 * @param option  the option
 * @param kind    what its value should be
 * @param dir     the directory of the file, or ""
 * @param v       the JSON value
 * @return        nonzero if it is valid
 */
static int add_key(at_config *c, const char *option, enum kind kind, const char *dir, yyjson_val *v) {
    switch (kind) {
    case TEXT:
        return add_text(c, option, v);
    case FOLDER:
        if (yyjson_is_str(v)) {
            add_path(c, option, dir, yyjson_get_str(v));
        }
        return yyjson_is_str(v);
    case SWITCH:
        if (yyjson_is_true(v)) {
            add(c, option);
        }
        return yyjson_is_bool(v);
    case LIST:
        return yyjson_is_arr(v) && add_many(c, option, v);
    case PAIRS:
        return yyjson_is_obj(v) && add_many(c, option, v);
    default:
        return 0;
    }
}

/* ---- reading the file ---- */

/**
 * Turns everything in a file into options.
 *
 * @param c      where to add them
 * @param part   the part that it is for
 * @param dir    the directory of the file, or ""
 * @param root   the JSON object
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int read_all(at_config *c, const char *part, const char *dir, yyjson_val *root, char *error, size_t size) {
    const size_t nkeys = sizeof keys / sizeof *keys;
    size_t       i, n;
    yyjson_val  *key, *value;
    yyjson_obj_foreach(root, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        size_t      k    = 0;
        while (k < nkeys && (strcmp(keys[k].key, name) != 0 || !strchr(keys[k].parts, part[0]))) {
            k++;
        }
        if (k == nkeys) {
            snprintf(error, size, "there is no setting \"%s\" for atlas %s", name, part);
            return 0;
        }

        if (yyjson_obj_get(root, name) != value) {
            snprintf(error, size, "\"%s\" is there twice", name);
            return 0;
        }
        if (!add_key(c, keys[k].option, keys[k].kind, dir, value)) {
            snprintf(error, size, "\"%s\" is not valid", name);
            return 0;
        }
    }
    return 1;
}

/**
 * Reads the text of a file with options.
 *
 * @param c      where to add the options; to be freed, also after an error
 * @param part   the part that it is for: "master", "agent" or "scheduler"
 * @param dir    the directory of the file, or ""
 * @param text   the text
 * @param len    its length
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
int at_config_parse(at_config *c, const char *part, const char *dir, const char *text, size_t len, char *error, size_t size) {
    yyjson_read_err  e;
    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM;
    yyjson_doc      *doc   = yyjson_read_opts((char *)(uintptr_t)text, len, flags, NULL, &e);
    if (!doc) {
        snprintf(error, size, "%s, at position %zu", e.msg, e.pos);
        return 0;
    }

    int ok = yyjson_is_obj(yyjson_doc_get_root(doc));
    if (ok) {
        ok = read_all(c, part, dir, yyjson_doc_get_root(doc), error, size);
    } else {
        snprintf(error, size, "there must be one object");
    }
    yyjson_doc_free(doc);
    return ok;
}

/**
 * Reads a file with options. Exits if it is not valid.
 *
 * @param c     where to add the options; to be freed
 * @param part  the part that it is for
 * @param path  the file
 */
void at_config_load(at_config *c, const char *part, const char *path) {
    size_t len, end          = strlen(path);
    char   error[512], *text = at_read_file(path, CONFIG_MAX, &len);
    if (!text) {
        at_die("cannot read %s", path);
    }

    /* The directory, without the name and what separates them. */
    while (end && path[end - 1] != '/' && path[end - 1] != '\\') {
        end--;
    }
    char *dir = at_xcalloc(1, end + 1);
    memcpy(dir, path, end > 1 ? end - 1 : end);

    if (!at_config_parse(c, part, dir, text, len, error, sizeof error)) {
        at_die("%s: %s", path, error);
    }
    free(dir);
    free(text);
}

/**
 * Frees options.
 *
 * @param c  the options
 */
void at_config_free(at_config *c) {
    for (int i = 0; i < c->n; i++) {
        free(c->args[i]);
    }
    free(c->args);
    memset(c, 0, sizeof *c);
}

/* ---- using it ---- */

/**
 * Finds the value of an option.
 *
 * @param c       the options
 * @param option  its name
 * @return        its value, or NULL
 */
const char *at_config_option(const at_config *c, const char *option) {
    for (int i = 0; i + 1 < c->n; i++) {
        if (strcmp(c->args[i], option) == 0) {
            return c->args[i + 1];
        }
    }
    return NULL;
}

/**
 * Replaces "--config FILE" in the arguments of a part by what is in the file.
 * Exits if that is not valid.
 *
 * @param part  the part
 * @param argc  the number of arguments; updated
 * @param argv  the arguments
 * @return      the new arguments, which stay for good
 */
char **at_config_args(const char *part, int *argc, char **argv) {
    static at_config c;
    int              at = 1;
    while (at < *argc && strcmp(argv[at], "--config") != 0) {
        at++;
    }
    if (at >= *argc) {
        return argv;
    }
    if (at + 1 == *argc) {
        at_die("--config needs a file");
    }

    add(&c, argv[0]);
    at_config_load(&c, part, argv[at + 1]);
    for (int i = 1; i < *argc; i++) {
        if (i != at && i != at + 1) {
            add(&c, argv[i]);
        }
    }
    *argc = c.n;
    return c.args;
}
