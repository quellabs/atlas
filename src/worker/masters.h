/* The session with the masters: this node reports to the leader after every
 * connect, and hands each message from it to the module that handles it.
 * Tasks keep running while no master can be reached. */
#ifndef ATLAS_MASTERS_H
#define ATLAS_MASTERS_H

void at_masters_start(void);
void at_masters_checked(void);

#endif
