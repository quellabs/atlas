/* The proof that a master of this cluster gave a task to a node: the leader signs every task that
 * it sends to a worker, and the worker keeps that in the container's label. After a recovery it
 * shows that the container is a task of this cluster. See docs/recovery.md. */
#ifndef ATLAS_PROOF_H
#define ATLAS_PROOF_H

#include "atlas/msg.h"
#include "net/tls.h"

void at_task_strip(at_task_start *start);
int  at_proof_sign(at_task_proof *p, const char *cluster, const char *node, const at_cert *cert, const char *dir, uint8_t signature[AT_MAX_SIGNATURE]);
int  at_proof_check(at_tls *tls, const char *cluster, const char *node, const at_task_proof *p, at_signer *who);
int  at_proof_in_time(const at_signer *who, uint64_t now);

#endif
