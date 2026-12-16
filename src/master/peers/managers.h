/* Managers, and what admins do as one: claims, stopping tasks, and the
 * document and secret that each manager has. An admin also lists managers and
 * removes them. See docs/managers.md. */
#ifndef ATLAS_MANAGERS_H
#define ATLAS_MANAGERS_H

#include "master/peers/peers.h"

int          at_managers_message(at_link *l, const at_frame *f, at_arena *arena);
int          at_managers_is_reserved(const char *name);
void         at_managers_tell_result(const char *owner, uint64_t epoch, const at_claim_result *result);
int          at_managers_document(const at_link *l, const at_frame *f, at_arena *arena);
int          at_managers_set_secret(const at_link *l, const at_frame *f, at_arena *arena);
int          at_managers_about(const at_link *l, const at_frame *f, at_arena *arena);
typedef void at_managers_fn(const char *id, void *ctx);
void         at_managers_each(at_managers_fn *each, void *ctx);
void         at_managers_list(const at_link *l, const at_frame *f);
int          at_managers_remove(const at_link *l, const at_frame *f, at_arena *arena);

#endif
