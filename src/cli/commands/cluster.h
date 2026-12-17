/* atlas cluster: remembers where the masters of a cluster are and makes it
 * the current one, switches to another, or lists those that this computer
 * knows. It only changes the settings on this computer; nothing is sent. */
#ifndef ATLAS_CLUSTER_COMMAND_H
#define ATLAS_CLUSTER_COMMAND_H

int at_cluster_command(int argc, char **argv);

#endif
