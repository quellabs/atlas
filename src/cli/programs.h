/* The parts of Atlas that keep running. Each is a process of its own, started
 * as `atlas NAME`: they share nothing but this executable. */
#ifndef ATLAS_PROGRAMS_H
#define ATLAS_PROGRAMS_H

int at_master_main(void);
int at_worker_main(void);
int at_supervisor_main(void);
int at_dev_main(int argc, char **argv);

#endif
