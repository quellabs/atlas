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
    PATH,   /* text: a path, as seen from the file */
    SWITCH, /* true or false */
    LIST,   /* of text */
    PAIRS   /* an object of text */
};

static const struct {
    const char *key;
    const char *parts; /* the first letters of the parts that have it */
    enum kind   kind;
} keys[] = {
    { "name",          "mw",  TEXT   },
    { "id",            "s",   TEXT   },
    { "tls",           "mws", PATH   },
    { "masters",       "w",   LIST   },
    { "master",        "ms",  TEXT   }, /* a master's: the first master; a supervisor's: the API of one */
    { "listen",        "m",   TEXT   },
    { "address",       "mw",  TEXT   },
    { "api",           "m",   TEXT   },
    { "api_advertise", "m",   TEXT   },
    { "web",           "m",   TEXT   },
    { "journal",       "m",   PATH   },
    { "new_cluster",   "m",   SWITCH },
    { "lost_after",    "m",   TEXT   },
    { "compact",       "m",   TEXT   },
    { "docker",        "w",   TEXT   },
    { "runtime",       "w",   TEXT   },
    { "cpu",           "w",   TEXT   },
    { "memory",        "w",   TEXT   },
    { "volumes",       "w",   PAIRS  },
    { "attributes",    "w",   PAIRS  },
    { "keep",          "w",   TEXT   },
    { "dns",           "w",   LIST   },
    { "standby",       "s",   SWITCH },
    { "services",      "s",   PATH   },
};

#define NKEYS (sizeof keys / sizeof *keys)

/* What the file says, for as long as the program runs. */
static yyjson_doc *doc;
static yyjson_val *values[NKEYS]; /* by the key's place in keys; or NULL */
static char       *paths[NKEYS];  /* PATH: as seen from here */
static char        numbers[NKEYS][32];
static char       *folder;    /* of the part that runs, or NULL */
static char       *file_name; /* its config.json, or NULL */

/* ---- reading the file ---- */

/**
 * Copies text.
 * @param s  the text
 * @return   the copy, to be freed
 */
static char *copy(const char *s) {
    char *c = at_xcalloc(1, strlen(s) + 1);
    memcpy(c, s, strlen(s));
    return c;
}

/**
 * Finds a key among those of a part.
 * @param part  the part
 * @param key   the key
 * @return      its place in keys, or NKEYS if the part has no such key
 */
static size_t find_key(const char *part, const char *key) {
    for (size_t k = 0; k < NKEYS; k++) {
        if (strcmp(keys[k].key, key) == 0 && strchr(keys[k].parts, part[0])) {
            return k;
        }
    }
    return NKEYS;
}

/**
 * Checks that every item of a list, or every value of an object, is text.
 * @param v  the array or object
 * @return   nonzero if they are
 */
static int all_text(yyjson_val *v) {
    size_t      i, n;
    yyjson_val *key, *item;
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item)) {
            return 0;
        }
    }

    yyjson_obj_foreach(v, i, n, key, item) {
        if (!yyjson_is_str(item)) {
            return 0;
        }
    }
    return 1;
}

/**
 * Checks that a value has the kind that its key takes.
 * @param kind  the kind
 * @param v     the value
 * @return      nonzero if it does
 */
static int has_kind(enum kind kind, yyjson_val *v) {
    switch (kind) {
    case TEXT:
        return yyjson_is_str(v) || yyjson_is_num(v);
    case PATH:
        return yyjson_is_str(v);
    case SWITCH:
        return yyjson_is_bool(v);

    case LIST:
        return yyjson_is_arr(v) && all_text(v);
    case PAIRS:
        return yyjson_is_obj(v) && all_text(v);
    default:
        return 0;
    }
}

/**
 * Keeps a value of the file, in the form in which it is handed out.
 * @param k    its key's place in keys
 * @param dir  the directory of the file, or ""
 * @param v    the value
 */
static void keep(size_t k, const char *dir, yyjson_val *v) {
    values[k] = v;

    /* A path is as seen from the file, unless it is absolute. */
    if (keys[k].kind == PATH) {
        const char *path = yyjson_get_str(v);
        paths[k]         = !*dir || at_path_absolute(path) ? copy(path) : at_path_join(dir, path);
    }
    if (yyjson_is_num(v)) {
        snprintf(numbers[k], sizeof numbers[k], "%.10g", yyjson_get_num(v));
    }
}

/**
 * Takes everything in a file.
 * @param part   the part
 * @param dir    the directory of the file, or ""
 * @param root   the object in it
 * @param error  set to what is wrong
 * @param size   room in error
 * @return       nonzero if it is valid
 */
static int take_all(const char *part, const char *dir, yyjson_val *root, char *error, size_t size) {
    size_t      i, n;
    yyjson_val *key, *value;

    yyjson_obj_foreach(root, i, n, key, value) {
        const char *name = yyjson_get_str(key);
        size_t      k    = find_key(part, name);
        if (k == NKEYS) {
            snprintf(error, size, "there is no setting \"%s\" for atlas %s", name, part);
            return 0;
        }

        if (values[k]) {
            snprintf(error, size, "\"%s\" is there twice", name);
            return 0;
        }
        if (!has_kind(keys[k].kind, value)) {
            snprintf(error, size, "\"%s\" is not valid", name);
            return 0;
        }
        keep(k, dir, value);
    }
    return 1;
}

/**
 * Reads the text of a file with settings, which then are those of this
 * program. What was read before is forgotten.
 * @param part   the part
 * @param dir    the directory of the file, against which paths count; or ""
 * @param text   the text
 * @param len    its length
 * @param error  set to what is wrong, if it is not valid
 * @param size   room in error
 * @return       nonzero if it is valid
 */
int at_config_parse(const char *part, const char *dir, const char *text, size_t len, char *error, size_t size) {
    yyjson_read_err  e;
    yyjson_read_flag flags = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_ALLOW_BOM;
    at_config_clear();
    doc = yyjson_read_opts((char *)(uintptr_t)text, len, flags, NULL, &e);
    if (!doc) {
        snprintf(error, size, "%s, at position %zu", e.msg, e.pos);
        return 0;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        snprintf(error, size, "there must be one object");
        at_config_clear();
        return 0;
    }

    if (!take_all(part, dir, root, error, size)) {
        at_config_clear();
        return 0;
    }
    return 1;
}

/**
 * Forgets the settings that were read.
 */
void at_config_clear(void) {
    for (size_t k = 0; k < NKEYS; k++) {
        free(paths[k]);
        paths[k]      = NULL;
        values[k]     = NULL;
        numbers[k][0] = 0;
    }
    yyjson_doc_free(doc);
    doc = NULL;
}

/**
 * Reads the file with the settings in a folder. Exits if it is not there, or
 * not valid.
 * @param part  the part
 * @param dir   the folder
 */
static void load(const char *part, const char *dir) {
    char  help[64], error[512];
    char *path = at_path_join(dir, "config.json");
    snprintf(help, sizeof help, "atlas %s --help", part);
    if (!at_path_exists(path)) {
        at_misuse(help, "there is no %s. To make such a folder, on your own computer: atlas %s --create-config NAME", path, part);
    }

    size_t len;
    char  *text = at_read_file(path, CONFIG_MAX, &len);
    if (!text) {
        at_die("cannot read %s", path);
    }
    if (!at_config_parse(part, dir, text, len, error, sizeof error)) {
        at_die("%s: %s", path, error);
    }

    free(text);
    folder    = copy(dir);
    file_name = path;
}

/**
 * Reads the arguments of a part: its folder, if it has one, and --leave. Its
 * settings are read from that folder. Exits if the arguments are not valid.
 * @param part  the part
 * @param argc  number of arguments
 * @param argv  the part's name, and its arguments
 * @return      nonzero if the part is asked to leave its cluster
 */
int at_config_read(const char *part, int argc, char **argv) {
    char help[64];
    int  leave = 0;
    snprintf(help, sizeof help, "atlas %s --help", part);

    /* The folder comes first. */
    int i = 1;
    if (argc > 1 && argv[1][0] != '-') {
        load(part, argv[1]);
        i = 2;
    }

    for (; i < argc; i++) {
        if (strcmp(argv[i], "--leave") == 0) {
            leave = 1;
            continue;
        }
        if (argv[i][0] != '-') {
            at_misuse(help, "\"%s\" does not belong here", argv[i]);
        }
        at_misuse(help, "there is no option %s: settings go in the config.json of the folder, which atlas %s --create-config NAME makes", argv[i], part);
    }
    return leave;
}

/* ---- using it ---- */

/**
 * Finds what the file says for a key of the part that runs.
 * @param key  the key
 * @return     its place in keys, or NKEYS if the file does not say it
 */
static size_t given(const char *key) {
    for (size_t k = 0; k < NKEYS; k++) {
        if (values[k] && strcmp(keys[k].key, key) == 0) {
            return k;
        }
    }
    return NKEYS;
}

/**
 * Gives a setting that is text, or a number written as text.
 * @param key  the key
 * @return     the text, or NULL if the file does not say it
 */
const char *at_config_text(const char *key) {
    size_t k = given(key);
    if (k == NKEYS) {
        return NULL;
    }
    return numbers[k][0] ? numbers[k] : yyjson_get_str(values[k]);
}

/**
 * Gives a setting that is a path, as seen from here rather than from the file.
 * @param key  the key
 * @return     the path, or NULL if the file does not say it
 */
const char *at_config_path(const char *key) {
    size_t k = given(key);
    return k == NKEYS ? NULL : paths[k];
}

/**
 * Gives a setting that is true or false.
 * @param key  the key
 * @return     nonzero if it is true; zero if it is false or not said
 */
int at_config_switch(const char *key) {
    size_t k = given(key);
    return k != NKEYS && yyjson_is_true(values[k]);
}

/**
 * Counts the items of a setting that is a list or an object.
 * @param key  the key
 * @return     how many there are; 0 if the file does not say it
 */
size_t at_config_count(const char *key) {
    size_t k = given(key);
    return k == NKEYS ? 0 : yyjson_get_len(values[k]);
}

/**
 * Gives an item of a setting that is a list, or a value of one that is an
 * object, with its name.
 * @param key   the key
 * @param i     the item's place, below at_config_count
 * @param name  set to the item's name, if it is an object; may be NULL
 * @return      the item
 */
const char *at_config_item(const char *key, size_t i, const char **name) {
    yyjson_val *v = values[given(key)];
    if (yyjson_is_arr(v)) {
        return yyjson_get_str(yyjson_arr_get(v, i));
    }

    /* An object: count its keys up to the one asked for. */
    yyjson_obj_iter it = yyjson_obj_iter_with(v);
    yyjson_val     *k  = yyjson_obj_iter_next(&it);
    for (size_t n = 0; n < i; n++) {
        k = yyjson_obj_iter_next(&it);
    }
    if (name) {
        *name = yyjson_get_str(k);
    }
    return yyjson_get_str(yyjson_obj_iter_get_val(k));
}

/**
 * Says that a setting has a value that the part cannot use, and exits.
 * @param key  the key
 * @param why  what is wrong with it
 */
void at_config_invalid(const char *key, const char *why) {
    at_die("%s: \"%s\" %s", file_name ? file_name : "the settings", key, why);
}

/**
 * Gives the folder of the part that runs.
 * @return  the folder, or NULL if it runs without one
 */
const char *at_config_folder(void) {
    return folder;
}

/**
 * Gives the file in which the part keeps the instance of its cluster that it
 * belongs to: in its folder, or for a worker without one in the current
 * directory. A master or a manager without a folder keeps none. See
 * docs/recovery.md.
 * @param part  the part
 * @return      the file, which stays; or NULL
 */
const char *at_config_instance_file(const char *part) {
    static char *path;
    if (!path && folder) {
        path = at_path_join(folder, "cluster.json");
    }
    if (path) {
        return path;
    }
    return strcmp(part, "worker") == 0 ? "cluster.json" : NULL;
}
