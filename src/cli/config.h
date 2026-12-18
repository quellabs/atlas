/* The settings of a part that keeps running: a master, a worker or a
 * supervisor. They are in the file config.json of the part's folder, as
 * "atlas PART --create-config NAME" makes it, and nowhere else: a part takes
 * no options for them. Without a folder, a part runs with the defaults.
 *
 *   {
 *     "name":    "node-1",
 *     "masters": ["10.0.0.1:7400", "10.0.0.2:7400"],
 *     "tls":     ".",                         its certificate is here as well
 *     "volumes": { "app-data": "/srv/app" }
 *   }
 *
 * The file is read once, when the part starts, and what it says stays for as
 * long as the program runs. */
#ifndef ATLAS_CONFIG_H
#define ATLAS_CONFIG_H

#include <stddef.h>

int  at_config_read(const char *part, int argc, char **argv);
int  at_config_parse(const char *part, const char *dir, const char *text, size_t len, char *error, size_t size);
void at_config_clear(void);

const char *at_config_text(const char *key);
const char *at_config_path(const char *key);
int         at_config_switch(const char *key);
size_t      at_config_count(const char *key);
const char *at_config_item(const char *key, size_t i, const char **name);

__attribute__((noreturn)) void at_config_invalid(const char *key, const char *why);

const char *at_config_folder(void);
const char *at_config_instance_file(const char *part);

#endif
