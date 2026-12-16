/* The cluster as the web page shows it, as JSON: its nodes, its managers and
 * their tasks. What the masters add of their own about each manager, such as
 * its document and its status, comes from a function (docs/web.md). */
#ifndef ATLAS_WEB_CLUSTER_H
#define ATLAS_WEB_CLUSTER_H

#include "core/view.h"

#include <yyjson.h>

typedef void at_web_manager_fn(yyjson_mut_doc *doc, yyjson_mut_val *manager, const char *id);

char *at_web_cluster_json(const char *cluster, const at_view *v, at_web_manager_fn *more, size_t *len);

#endif
