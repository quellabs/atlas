/* The services to run, as described by a JSON file:
 *
 *   {
 *     "services": {
 *       "web": {
 *         "image":  "nginx:1.29",
 *         "count":  3,                      how many copies; default 1
 *         "overlap": false,                 replace a copy only once it is known to be gone; default true
 *         "cpu":    0.5,                    CPUs; default 0.1
 *         "memory": "256m",                 default "64m"
 *         "args":   ["nginx", "-g", "..."], default: the image's
 *         "env":    { "NAME": "value" },
 *         "ports":  ["8080:80", "53:53/udp", "8081:81/local"],
 *         "mounts": ["data:/app/storage", "config:/etc/app:ro"],
 *         "stop_timeout": 60,               seconds; default 10
 *         "health": { "command": "wget -qO- localhost", "every": 10, "grace": 30 }
 *                                           or only the command
 *         "restarted": "2026-12-16T10:00:00Z"
 *                                           any text; a change replaces every copy, as
 *                                           Restart on the web page does
 *         "constraints": [["disk", "IS", "ssd"], ["rack", "UNIQUE"]]
 *                                           where its copies may run, by the nodes'
 *                                           attributes; see services/constraints.h
 *       }
 *     }
 *   }
 *
 * Anything unknown, duplicate or out of range makes the whole file invalid. */
#ifndef ATLAS_SPEC_H
#define ATLAS_SPEC_H

#include "atlas/msg.h"
#include "services/constraints.h"

/* A task is called SERVICE.HASH.COPY, where COPY is random. */
#define AT_HASH_LEN       8
#define AT_COPY_LEN       8
#define AT_SERVICE_ID_MAX (AT_ID_MAX - AT_HASH_LEN - AT_COPY_LEN - 2)

#define AT_SERVICES_MAX 1000
#define AT_COPIES_MAX   1000

/* The format of the status that a supervisor publishes (docs/web.md). */
#define AT_SERVICES_FORMAT "atlas.services/1"

typedef struct {
    at_task        task; /* its group is the service's name; its ID is not set */
    uint32_t       count;
    int            overlap;   /* a copy may be replaced while its node may still run it */
    const char    *restarted; /* when it was last restarted, as text; or NULL */
    at_constraint *constraints;
    uint32_t       nconstraints;
    char           hash[AT_HASH_LEN + 1]; /* differs when the task or its constraints do */
} at_service;

typedef struct {
    struct yyjson_doc *doc; /* owns most text */
    at_service        *items;
    size_t             n;
} at_services;

int  at_services_parse(at_services *out, const char *text, size_t len, char *error, size_t size);
void at_services_free(at_services *s);

const at_service *at_services_find(const at_services *s, const char *name);
int               at_services_allows(const at_service *s, const at_node_info *n);

#endif
