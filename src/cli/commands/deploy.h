/* The services of a supervisor: atlas deploy stores their description and
 * follows how it goes; atlas services prints what was deployed, and atlas
 * status how the services are doing. */
#ifndef ATLAS_DEPLOY_H
#define ATLAS_DEPLOY_H

#include "cli/commands/admin.h"

const at_command *at_deploy_parse(int argc, char **argv);

#endif
