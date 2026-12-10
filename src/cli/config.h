/* A file with the options of a part that keeps running, for "--config":
 *
 *   {
 *     "name":    "node-1",
 *     "masters": ["10.0.0.1:7400", "10.0.0.2:7400"],
 *     "tls":     "node-1",                    a directory, next to the file
 *     "volumes": { "app-data": "/srv/app" }
 *   }
 *
 * Each key stands for an option. They are put in front of the options that
 * were typed, so that those win. */
#ifndef ATLAS_CONFIG_H
#define ATLAS_CONFIG_H

#include <stddef.h>

/* Zero-initialize. */
typedef struct {
    char **args; /* ends with NULL, unless there are none */
    int    n;
} at_config;

int  at_config_parse(at_config *c, const char *part, const char *dir, const char *text, size_t len, char *error, size_t size);
void at_config_load(at_config *c, const char *part, const char *path);
void at_config_free(at_config *c);

const char *at_config_option(const at_config *c, const char *option);

char **at_config_args(const char *part, int *argc, char **argv);

#endif
