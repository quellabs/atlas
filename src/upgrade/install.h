/* The program that is running, and replacing it. Next to its file are:
 *
 *   atlas.new      the program that is to replace it
 *   atlas.old      the one before it (or .old2, and so on)
 *   atlas.upgrade  what the leader said of it, with its signature
 *   atlas.refused  the same, of one that did not work here */
#ifndef ATLAS_INSTALL_H
#define ATLAS_INSTALL_H

#include "net/program.h"

#define AT_EXIT_UPGRADE 85 /* exit status: start me again, as the new program */

void              at_install_start(void);
const char       *at_install_path(void);
char             *at_install_file(const char *suffix);
const at_program *at_install_self(void);
const at_program *at_install_record(void);

int  at_install_refused(const at_program *p);
int  at_install_present(const at_program *p);
int  at_install_make_runnable(const char *path);
int  at_install_remember(const at_program *p);
void at_install_refuse(void);
void at_install_restart(void);
int  at_install_status(int status);

#endif
