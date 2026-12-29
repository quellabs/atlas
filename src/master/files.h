/* How many files this master may open. It takes one for every connection, so
 * for every worker: with the limit of 1024 that many Linux systems start a
 * program with, about a thousand workers would be all. */
#ifndef ATLAS_MASTER_FILES_H
#define ATLAS_MASTER_FILES_H

#include <stdint.h>

void at_files_raise(void);
int  at_files_out(void);
void at_files_tick(uint64_t now);

#endif
