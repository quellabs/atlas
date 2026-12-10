/* Being upgraded: a part of Atlas that is connected to the leader replaces its
 * own program when the leader says so. */
#ifndef ATLAS_UPDATER_H
#define ATLAS_UPDATER_H

#include "atlas/session.h"

enum at_updater_result {
    AT_UPDATER_OTHER,  /* the message is about something else */
    AT_UPDATER_WORKS,  /* on it */
    AT_UPDATER_RESTART /* this part has to stop now */
};

int         at_updater_message(const at_net *net, at_client *c, const at_frame *f);
const char *at_updater_install(const at_program *p);

#endif
