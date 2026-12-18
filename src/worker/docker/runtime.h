/* Docker, as the container system of the worker (worker/runtime.h): its
 * Engine API, over its socket or named pipe (docker.h). Atlas's containers
 * carry labels: atlas.cluster, atlas.node, atlas.owner, atlas.task,
 * atlas.record, and atlas.check if Atlas gave them a health check. */
#ifndef ATLAS_DOCKER_RUNTIME_H
#define ATLAS_DOCKER_RUNTIME_H

#include "worker/runtime.h"

const at_runtime *at_docker_runtime(void);
char             *at_docker_container_json(const at_runtime_spec *s);

#endif
