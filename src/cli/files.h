/* Files and directories with settings. */
#ifndef ATLAS_FILES_H
#define ATLAS_FILES_H

#include <stddef.h>

#define AT_PRIVATE 0600 /* only we can read it */
#define AT_PUBLIC  0644
#define AT_PROGRAM 0755

int   at_path_absolute(const char *path);
char *at_path_join(const char *dir, const char *name);
char *at_path_resolve(const char *path);
int   at_path_exists(const char *path);

void at_make_folder(const char *path, int mode);
int  at_replace_file(const char *path, const char *text, size_t len, int mode);
void at_copy_file(const char *from, const char *to, size_t max, int mode);
void at_copy_certificates(const char *from, const char *to);

#endif
