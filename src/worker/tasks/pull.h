/* Pulling the image of a task that this machine does not have. The master gives the
 * login for its registry, if there is one; the master also asks whether a
 * login that an admin wants stored works. See "Logins for registries" in
 * docs/security.md. */
#ifndef ATLAS_PULL_H
#define ATLAS_PULL_H

#include "worker/tasks/tasks.h"

void at_pull_ask_login(at_worker_task *t);
void at_pull_ask_again(void);
void at_pull_login(const at_frame *f);
void at_pull_check_login(const at_frame *f);

#endif
