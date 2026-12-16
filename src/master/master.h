/* What every part of the master shares: the network, the cluster state that
 * the masters agree on through the replica, and the master's own settings. It
 * owns them; the other modules reach them only through these functions.
 *
 * Nothing changes the state directly. A change is committed: proposed to the
 * masters, and applied by state/apply.c once most of them have it. */
#ifndef ATLAS_MASTER_H
#define ATLAS_MASTER_H

#include "atlas/session.h"
#include "core/cluster.h"
#include "master/state/replica.h"

/* The kinds of record that the masters commit. Their numbers are saved, so
 * they never change. */
enum at_master_record {
    R_ADMIT = 2,       /* id; num = requested epoch; data = role, nonce */
    R_NODE_UP,         /* id; data = node_report */
    R_NODE_DOWN,       /* id */
    R_NODE_LOST,       /* id */
    R_TASK_STATUS,     /* id = node; data = task_status */
    R_CLAIM,           /* id = owner; num = epoch; data = claim */
    R_TASK_STOP,       /* num = epoch, or 0 if not fenced: an admin; data = task_ref */
    R_TASK_SEEN,       /* num = epoch; data = task_ref */
    R_DOCUMENT,        /* id = name; num = nonce; data = the document */
    R_VERSION,         /* num = the AT_STATE_VERSION of the records after it */
    R_REMOVE,          /* id = a manager; num = nonce */
    R_BLOCK,           /* num = nonce; data = an at_block_set of the block, with the admin's certificate */
    R_ADOPT,           /* id = node; data = an at_adopt, of a task that it has */
    R_NODE_REMOVE,     /* id; num = nonce */
    R_RECOVERY,        /* num = the AT_STATE_VERSION from here on; data = an at_recovered: see docs/recovery.md */
    R_RECOVERED,       /* num = nonce: claims may be made again */
    R_NODE_UNVERIFIED, /* id; data = node_report: it cannot show where its containers come from */
    R_TRUST,           /* id = an unverified node; num = nonce; data = the admin who trusts it */
    R_DOCUMENT_IF,     /* id = name; num = nonce; data = the at_text_hash of the one it replaces, then the document */
    R_SAVED = 100      /* this and higher: a part of a snapshot, plus its at_saved_kind */
};

void at_master_open(const char *tls_dir);
void at_master_close(void);

at_net             *at_master_net(void);
at_server          *at_master_server(void);
void                at_master_set_server(at_server *server);
at_replica         *at_master_replica(void);
void                at_master_set_replica(at_replica *replica);
at_replica_options *at_master_options(void);
const char         *at_master_tls_dir(void);
at_cluster         *at_master_cluster(void);
void                at_master_new_cluster(void);
uint64_t            at_master_now(void);
int                 at_master_leading(void);
int                 at_master_stopping(void);
void                at_master_stop(void);
void                at_master_commit(int type, const char *id, uint64_t num, const void *data, size_t len);

#endif
