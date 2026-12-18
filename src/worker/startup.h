/* Starting the worker: it asks the container system what this machine has, takes over the
 * containers that a previous run left behind (they are labelled with their
 * task), and then connects to the masters. Until the system answers it tries
 * again. */
#ifndef ATLAS_STARTUP_H
#define ATLAS_STARTUP_H

void at_startup_begin(void);
void at_startup_close(void);

#endif
