/* Who is on our own network. */
#ifndef ATLAS_NAMES_ACCESS_H
#define ATLAS_NAMES_ACCESS_H

#include <stdint.h>

int at_access_private(const uint8_t ip[4]);
int at_access_near(const uint8_t ip[4], const uint8_t own[4], const uint8_t mask[4]);

void at_access_refresh(void);
int  at_access_local(const uint8_t ip[4]);

#endif
