/* The keeper: what a part turns into when it is to be upgraded. It starts the
 * new program as a process of its own, and puts the old one back if that does
 * not get anywhere. It stays until that process ends, so that whoever started
 * the part, such as systemd, sees one process that keeps running. */
#ifndef ATLAS_KEEPER_H
#define ATLAS_KEEPER_H

int at_keeper_run(int status, char **argv);

/* For the process that the keeper has started. */
void at_keeper_child(void);
void at_keeper_ready(void);

#endif
