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
    PAIRS,  /* an object of text */
    PAGE    /* text, or false for none */
};

static const struct {
    const char *key, *option;
    const char *parts; /* their letters, see letter_of */
    enum kind   kind;
} keys[] = {
    { "name",          "--name",          "mw",    TEXT   },
    { "id",            "--id",            "son",   TEXT   },
    { "tls",           "--tls",           "mwson", PATH   },
    { "masters",       "--master",        "mwo",   LIST   },
    { "master",        "--master",        "sn",    TEXT   }, /* the API of one */
    { "listen",        "--listen",        "mn",    TEXT   },
    { "address",       "--address",       "mw",    TEXT   },
    { "api",           "--api",           "m",     TEXT   },
    { "api_advertise", "--api-advertise", "m",     TEXT   },
    { "journal",       "--journal",       "m",     PATH   },
    { "new_cluster",   "--new-cluster",   "m",     SWITCH },
    { "lost_after",    "--lost-after",    "m",     TEXT   },
    { "docker",        "--docker",        "w",     TEXT   },
    { "cpu",           "--cpu",           "w",     TEXT   },
    { "memory",        "--memory",        "w",     TEXT   },
    { "volumes",       "--volume",        "w",     PAIRS  },
    { "keep",          "--keep",          "w",     TEXT   },
    { "standby",       "--standby",       "so",    SWITCH },
    { "web",           "--web",           "s",     PAGE   },
    { "dns",           "--dns",           "w",     LIST   },
    { "forward",       "--forward",       "n",     LIST   },
    { "ttl",           "--ttl",           "n",     TEXT   },
    { "stale",         "--stale",         "n",     TEXT   },
    { "program",       "--program",       "o",     LIST   },
};

/**
 * Returns the command that starts a part.
 * @param part  the part; "manager" is one of your own
 * @return      the command, without "atlas"
 */
const char *at_part_command(const char *part) {
    if (strcmp(part, "names") == 0) {
        return "manager names";
    }
    return strcmp(part, "supervisor") == 0 ? "manager supervisor" : part;
}

/**
 * Returns the letter that stands for a part.
 * @param part  the part
 * @return      m for master, w for worker, s for supervisor, o for a manager of
 *              your own
 */
static char letter_of(const char *part) {
    return strcmp(part, "manager") == 0 ? 'o' : part[0];
}

/* ---- from keys to options ---- */

/**
 * Adds an argument.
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
 * @param c       the arguments
 * @param option  the option
 * @param v       the JSON array or object
 * @return        nonzero if it is valid
 */
static int add_many(at_config *c, const char *option, yyjson_val *v) {
    size_t      i, n;
    yyjson_val *key, *item;

    /* A list: the option once for every item. */
    yyjson_arr_foreach(v, i, n, item) {
        if (!yyjson_is_str(item)) {
            return 0;
        }
        add(c, option);
        add(c, yyjson_get_str(item));
    }

    /* An object: the option once for every pair, as KEY=VALUE. */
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
    case PATH:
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

    case PAGE:
        if (yyjson_is_false(v)) {
            add(c, "--no-web");
        }
        return yyjson_is_bool(v) || (yyjson_is_str(v) && add_text(c, option, v));
    default:
        return 0;
    }
}

/* ---- reading the file ---- */

/**
 * Turns everything in a file into options.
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

        /* Find the key among those of this part. */
        while (k < nkeys && (strcmp(keys[k].key, name) != 0 || !strchr(keys[k].parts, letter_of(part)))) {
            k++;
        }
        if (k == nkeys) {
            snprintf(error, size, "there is no setting \"%s\" for atlas %s", name, at_part_command(part));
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
 * @param c      where to add the options; to be freed, also after an error
 * @param part   the part that it is for: "master", "worker" or "supervisor"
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

static const char *settings_folder; /* of the part that runs, or NULL */

/**
 * Takes the folder with settings, which is the first argument of a part, and
 * replaces it by the options in there. Exits if those are not valid.
 * @param part  the part
 * @param argc  the number of arguments; updated
 * @param argv  the arguments
 * @return      the new arguments, which stay for good
 */
char **at_config_args(const char *part, int *argc, char **argv) {
    static at_config c;
    if (*argc < 2 || argv[1][0] == '-') {
        return argv;
    }

    char *path = at_path_join(argv[1], "config.json");
    if (!at_path_exists(path)) {
        char help[64];
        snprintf(help, sizeof help, "atlas %s --help", at_part_command(part));
        at_misuse(help, "there is no %s. To make such a folder, on your own computer: atlas %s --create-config NAME", path, at_part_command(part));
    }

    settings_folder = argv[1];
    add(&c, argv[0]);
    at_config_load(&c, part, path);
    for (int i = 2; i < *argc; i++) {
        add(&c, argv[i]);
    }
    free(path);
    *argc = c.n;
    return c.args;
}

/**
 * Tells where the part that runs keeps which instance of the cluster it
 * belongs to: in its folder with settings. A worker without one keeps it in
 * the current directory; a manager or a master without one keeps nothing. See
 * docs/recovery.md.
 * @param part  the part
 * @return      the file, which stays; or NULL
 */
const char *at_config_instance_file(const char *part) {
    static char *path;
    if (!path && settings_folder) {
        path = at_path_join(settings_folder, "cluster.json");
    }
    if (path) {
        return path;
    }
    return strcmp(part, "worker") == 0 ? "cluster.json" : NULL;
}
