/* The cluster state: nodes, tasks, and the rules for changing them.
 *
 * Deterministic: no I/O, no clock, no randomness. Applying the same changes in
 * the same order always gives the same state, which is what lets the journal
 * rebuild it now, and Raft replicate it later. */
#ifndef ATLAS_CLUSTER_H
#define ATLAS_CLUSTER_H

#include "atlas/state.h"
#include "core/map.h"

/* Tasks that have ended are kept for people to look at: the last ones of each
 * group, and the last ones of all. But one whose node has not confirmed the end
 * is always kept. The node may be away, with the task still running, and must be
 * told to stop it when it returns. So is one whose owner still has to say that
 * it knows; if it has too many of those, it cannot claim more. */
#define AT_KEEP_PER_GROUP 20
#define AT_KEEP_ENDED     1000
#define AT_KEEP_UNSEEN    1000

/* Indexes: so that a node, a task, or the tasks of a node, a manager or a group
 * are found without looking through all of them. They follow from the nodes
 * and tasks, and are never saved; loading a cluster files every task again.
 * Every list keeps its tasks in the order of the cluster's array of tasks,
 * except the two of tasks that may be forgotten, whose order does not count.
 * at_cluster_verify checks them. */
enum at_task_link {
    AT_LINK_NODE,            /* the tasks of a node */
    AT_LINK_OWNER,           /* the tasks of a manager */
    AT_LINK_NAMED,           /* the tasks of a group, whoever owns them */
    AT_LINK_FORGETTABLE,     /* the tasks of one manager's group that may be forgotten */
    AT_LINK_FORGETTABLE_ALL, /* all tasks that may be forgotten */
    AT_LINKS
};

typedef struct at_cluster_task at_cluster_task;

typedef struct {
    at_cluster_task *first, *last;
    size_t           n;
} at_task_list;

/* What the indexes know of a manager that has tasks. */
typedef struct {
    at_task_list tasks;
    size_t       unseen; /* of those, that have ended and that it has not seen */
} at_owner;

typedef struct {
    char         id[AT_ID_MAX + 1];
    char         os[AT_ID_MAX + 1], arch[AT_ID_MAX + 1];
    uint8_t      status; /* enum at_node_status */
    at_resources total;
    uint64_t     used_cpu, used_memory;
    const char **volumes; /* names, owned by the node */
    uint32_t     nvolumes;
    const char **attributes; /* "name=value", owned by the node */
    uint32_t     nattributes;
    char         address[AT_ADDR_MAX + 1];  /* see at_node_report */
    int          joined;                    /* it has been up since the cluster was last recovered */
    char         trusted_by[AT_ID_MAX + 1]; /* the admin who trusts it while it is unverified; or "" */
    uint64_t     down_since;                /* the master's own clock; not part of the state */
    at_task_list tasks;                     /* an index: its tasks */
} at_node;

struct at_cluster_task {
    at_arena      arena;
    at_task_start spec; /* owner and task, owned by the arena */
    at_node      *node;
    uint8_t       state; /* enum at_task_state */
    int32_t       exit_code;
    char          message[256];
    uint64_t      epoch, seq;        /* the claim that created it */
    uint8_t       health;            /* enum at_health */
    int           stop;              /* its manager wants it stopped */
    uint64_t      ended;             /* its node confirmed the end; a later end has a higher number */
    int           unseen;            /* its owner is to say so when it knows of the end, and has not yet */
    char          by[AT_ID_MAX + 1]; /* taken over with the proof of this master; or "" */
    uint64_t      by_made;           /* when that master's certificate was made */
    int           taken_over;        /* a recovery took it over from a worker */

    /* Where the indexes have it. */
    struct {
        at_cluster_task *prev, *next;
    } link[AT_LINKS];

    at_owner     *owner;
    at_task_list *named;
    at_task_list *forgettable;  /* while it may be forgotten: its group's list of those; else NULL */
    int           filed_unseen; /* it is counted in its owner's unseen */
};

typedef struct {
    char     name[AT_ID_MAX + 1];
    uint8_t *data;
    size_t   len;
} at_stored_document;

/* See at_block_info; with the block as the admin signed it. */
typedef struct {
    char     id[AT_ID_MAX + 1], by[AT_ID_MAX + 1];
    int      blocked;
    uint64_t until, by_made, at;
    at_buf   record; /* the at_block */
    size_t   cert;   /* of the admin who signed it, in the cluster's certs */
} at_stored_block;

typedef struct {
    void  (*node_changed)(const at_node *n, void *ctx);
    void  (*task_changed)(const at_cluster_task *t, void *ctx);
    void *ctx;
} at_cluster_events;

typedef struct {
    at_fence           *fence;
    at_node           **nodes;
    at_cluster_task   **tasks;
    size_t              nnodes, ntasks, tasks_cap;
    at_stored_document *documents;
    size_t              ndocuments;
    at_stored_block    *blocks; /* all that was done, in order; also what was undone */
    size_t              nblocks;
    at_buf             *certs; /* of the admins who signed those, each once */
    size_t              ncerts;
    uint64_t            revision; /* raised by the caller for every change it applies */
    uint64_t            ended;    /* the last number given to a confirmed end */
    int                 version;  /* of what the masters save, an AT_STATE_VERSION; 0 until they agreed on one */
    /* The statements of this instance, from its first recovery on: see
     * docs/recovery.md. Decoded from chain_data, which they point into. */
    at_chain          chain;
    at_arena          chain_arena;
    at_buf            chain_data;
    int               recovering; /* claims are refused until it is done */
    at_buf            history;    /* the blocks that the last recovery started from, an encoded at_block_set */
    at_cluster_events events;

    /* The indexes. */
    at_map      *node_ids;    /* at_node, by ID */
    at_map      *task_ids;    /* at_cluster_task, by owner and ID */
    at_map      *owners;      /* at_owner, by ID */
    at_map      *named;       /* at_task_list, by group */
    at_map      *forgettable; /* at_task_list, by owner and group */
    at_task_list forgettable_all;
} at_cluster;

at_cluster *at_cluster_create(const at_cluster_events *events);
void        at_cluster_free(at_cluster *c);

at_node            *at_cluster_node(const at_cluster *c, const char *id);
at_cluster_task    *at_cluster_find_task(const at_cluster *c, const char *owner, const char *id);
const at_task_list *at_cluster_named(const at_cluster *c, const char *group);
size_t              at_cluster_taken_ports(const at_node *n, at_taken_port **out);

int  at_cluster_recover(at_cluster *c, const uint8_t *chain, size_t len);
void at_cluster_adopt(at_cluster *c, const char *id, const at_adopt *m);
int  at_cluster_doubtful(const at_cluster *c, const at_cluster_task *t);
void at_cluster_node_unverified(at_cluster *c, const char *id, const at_node_report *report);
void at_cluster_trust(const at_cluster *c, const char *id, const char *by);
void at_cluster_node_up(at_cluster *c, const char *id, const at_node_report *report);
void at_cluster_node_down(at_cluster *c, const char *id);
void at_cluster_node_lost(at_cluster *c, const char *id);
int  at_cluster_remove_node(at_cluster *c, const char *id);

void at_cluster_task_status(at_cluster *c, const char *node, const at_task_status *s);

at_cluster_task *at_cluster_task_stop(at_cluster *c, uint64_t epoch, const at_task_ref *ref);

void at_cluster_task_seen(at_cluster *c, uint64_t epoch, const at_task_ref *ref);

void at_cluster_claim(at_cluster *c, const char *owner, uint64_t epoch, const at_claim *claim, int keep,
                      at_claim_result *result);

const at_stored_document *at_cluster_document(const at_cluster *c, const char *name);
void                      at_cluster_check_version(uint64_t version);
void                      at_cluster_set_version(at_cluster *c, uint64_t version);
void                      at_cluster_set_document(at_cluster *c, const char *name, const uint8_t *data, size_t len);

void                   at_cluster_block(at_cluster *c, const at_block_info *info, const at_block *b, const at_cert *cert);
void                   at_cluster_clear_blocks(at_cluster *c);
const at_stored_block *at_cluster_find_block(const at_cluster *c, const char *id);
size_t                 at_cluster_count_blocks(const at_cluster *c);
int                    at_cluster_is_blocked(const at_cluster *c, const char *id, uint64_t made);
at_block_info          at_cluster_show_block(const at_stored_block *b);
void                   at_cluster_block_set(const at_cluster *c, at_arena *arena, at_block_set *out);

int    at_cluster_manager(const at_cluster *c, const char *id, at_manager_info *info);
size_t at_cluster_remove_manager(at_cluster *c, const char *id);

/* ---- saving and loading the whole state (snapshot.c) ---- */

enum at_saved_kind {
    AT_SAVED_EPOCH,
    AT_SAVED_NODE,
    AT_SAVED_TASK,
    AT_SAVED_ENDED,
    AT_SAVED_REVISION,
    AT_SAVED_DOCUMENT,
    AT_SAVED_VERSION,    /* comes first; num = the version of all this */
    AT_SAVED_BLOCK,      /* data = an at_saved_block; after the certificates */
    AT_SAVED_CHAIN,      /* data = an at_chain */
    AT_SAVED_RECOVERING, /* the cluster is recovering */
    AT_SAVED_JOINED,     /* id = a node that has joined since; after the nodes */
    AT_SAVED_CERT,       /* num = its place; data = the certificate of an admin who signed a block */
    AT_SAVED_TRUSTED,    /* id = an unverified node; data = the admin who trusts it; after the nodes */
    AT_SAVED_HISTORY     /* data = the blocks that the last recovery started from */
};

typedef void (*at_save_cb)(int kind, const char *id, uint64_t num, const uint8_t *data, size_t len, void *ctx);

void at_cluster_save(const at_cluster *c, at_save_cb save, void *ctx);
int  at_cluster_load(at_cluster *c, int kind, const char *id, uint64_t num, const uint8_t *data, size_t len);

/* Only for snapshot.c. */
at_node *at_cluster_add_node(at_cluster *c, const char *id, const char *os, const char *arch);
int      at_cluster_load_task(at_cluster *c, const at_saved_task *m);
void     at_cluster_set_volumes(at_node *n, const char *const *volumes, uint32_t nvolumes);
void     at_cluster_set_attributes(at_node *n, const char *const *attributes, uint32_t nattributes);
int      at_cluster_set_chain(at_cluster *c, const uint8_t *chain, size_t len);

/* ---- checking the indexes (verify.c) ---- */

const char *at_cluster_verify(const at_cluster *c);

#endif
