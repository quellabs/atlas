/* Starting the parts of Atlas that keep running: atlas master, worker,
 * manager and dev. Each reads the settings in its folder, or makes such a
 * folder with --create-config, or forgets its cluster with --leave. */
#ifndef ATLAS_PARTS_H
#define ATLAS_PARTS_H

int at_parts_run(int argc, char **argv);

#endif
