/* The folder with the settings of a part that keeps running, as made by
 * "--create-config". It has a file config.json:
 *
 *   {
 *     "name":    "node-1",
 *     "masters": ["10.0.0.1:7400", "10.0.0.2:7400"],
 *     "tls":     ".",                         its certificate is here as well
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

const char *at_part_command(const char *part);

char      **at_config_args(const char *part, int *argc, char **argv);
const char *at_config_instance_file(const char *part);

#endif
