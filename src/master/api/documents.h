/* The documents of managers on the admins' web page: reading one, and storing
 * one only if it is still the one the admin was looking at. The masters do not
 * look inside; the supervisor's description of its services is one. See
 * docs/web.md. */
#ifndef ATLAS_MASTER_DOCUMENTS_H
#define ATLAS_MASTER_DOCUMENTS_H

#include "web/http.h"

#include <stdint.h>

void at_documents_get(at_http_request *r, const char *manager);
void at_documents_set(at_http_request *r);
void at_documents_stored(uint64_t nonce, int ok, const char *hash);
void at_documents_gone(const at_http_request *r);
void at_documents_stop(void);

#endif
