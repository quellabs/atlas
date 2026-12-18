/* The help that "atlas --help" and "atlas COMMAND --help" show: one text for
 * each command, all in the same layout. */
#ifndef ATLAS_CLI_HELP_H
#define ATLAS_CLI_HELP_H

int at_help_asked(int argc, char **argv);
int at_help_print(const char *command);

#endif
