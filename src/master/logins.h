/* The logins for registries that images come from. They are one of the
 * cluster's documents, encrypted: whoever gets hold of a journal cannot use
 * them. The key is in a file next to the journal, the same one for each master:
 * the leader makes it, and gives it to the others. */
#ifndef ATLAS_LOGINS_H
#define ATLAS_LOGINS_H

#include "core/cluster.h"

struct yyjson_doc;

void           at_logins_start(const char *journal);
void           at_logins_stop(void);
int            at_logins_make_key(void);
int            at_logins_set_key(const uint8_t *data, size_t len);
const uint8_t *at_logins_key(void);

struct yyjson_doc *at_logins_open(const at_stored_document *d);
void               at_logins_close(struct yyjson_doc *doc);
at_login           at_logins_find(struct yyjson_doc *doc, const char *registry);
int                at_logins_change(const at_stored_document *d, const at_login *change, at_buf *out);

#endif
