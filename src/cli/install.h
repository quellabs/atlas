/* The commands "atlas install" and "atlas uninstall": let systemd run a part
 * of Atlas, also after a restart of the machine. */
#ifndef ATLAS_INSTALL_H
#define ATLAS_INSTALL_H

int at_install_command(int argc, char **argv);
int at_uninstall_command(int argc, char **argv);

#endif
