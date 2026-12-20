/* Atlas messages: what goes inside frames, and how it is encoded.
 *
 * Encoding: integers are big-endian, strings are a u16 length plus bytes, and
 * lists are a u16 count plus items. Decoding rejects anything malformed, out of
 * range or left over, so a decoded message is always valid. */
#ifndef ATLAS_MSG_H
#define ATLAS_MSG_H

#include "atlas/net.h"

/* The language that programs speak, and the oldest one that they still
 * understand. The two sides of a connection speak the older one's. See
 * docs/upgrade.md for when to raise these. A build may set them, for tests. */
#ifndef AT_PROTOCOL_VERSION
#define AT_PROTOCOL_VERSION 1
#endif
#define AT_PROTOCOL_OLDEST 1

/* The same for what the masters save, which they all have to agree on. It has
 * nothing to do with the language. */
#ifndef AT_STATE_VERSION
#define AT_STATE_VERSION 1
#endif
#define AT_STATE_OLDEST 1

#define AT_ID_MAX             63 /* [a-z0-9][a-z0-9._-]* */
#define AT_TEXT_MAX           1024
#define AT_MIN_MEMORY         (6u * 1024u * 1024u) /* Docker's minimum */
#define AT_MAX_ARGS           256
#define AT_MAX_ENV            256
#define AT_MAX_PORTS          64
#define AT_MAX_MOUNTS         64    /* of a task */
#define AT_MAX_VOLUMES        64    /* of a node */
#define AT_MAX_ATTRIBUTES     64    /* of a node */
#define AT_MAX_TAKEN          65535 /* ports of a node */
#define AT_PATH_MAX           1024
#define AT_DEFAULT_STOP_MS    10000
#define AT_MAX_STOP_MS        (60u * 60u * 1000u)
#define AT_DEFAULT_CHECK_MS   10000
#define AT_DEFAULT_GRACE_MS   30000
#define AT_MAX_CHECK_MS       (60u * 60u * 1000u)
#define AT_MAX_PLACEMENTS     256
#define AT_MAX_CONDITIONS     256
#define AT_MAX_REPORTED_TASKS 4096
#define AT_MAX_CHAIN          256 /* recoveries of one cluster */
#define AT_MAX_MASTERS        9
#define AT_MAX_BLOCKS         4096           /* of certificates, with those that were undone */
#define AT_MAX_BLOCK_SET      (512u * 1024u) /* bytes: the blocks that workers keep, encoded */
#define AT_MAX_CERT           4096           /* bytes of a certificate */
#define AT_MAX_MANAGERS       4096           /* in a list */
#define AT_MAX_CENSUS         4096           /* workers that report to a master that has lost its cluster, and nodes that do not */
#define AT_MAX_ENTRIES        1024           /* of Raft's log, in a message */
#define AT_ADDR_MAX           63
#define AT_API_LISTEN         "127.0.0.1:7401"               /* where a master listens for managers, unless told */
#define AT_WEB_LISTEN         "127.0.0.1:7402"               /* where a master serves the web page, unless told */
#define AT_MAX_RECORD         (AT_FRAME_MAX_PAYLOAD - 4096u) /* a claim or such; a little less than fits in a frame, so that it fits in other messages */
#define AT_MAX_DOCUMENT       (512u * 1024u)
#define AT_MAX_STATUS         (64u * 1024u) /* what a manager publishes of itself */
#define AT_MAX_LOG            (512u * 1024u)
#define AT_MAX_LOG_LINES      10000
#define AT_MAX_SERVERS        10000
#define AT_MAX_PIECE          (256u * 1024u) /* of a program */
#define AT_MAX_SIGNATURE      128
#define AT_HASH               32 /* bytes */
#define AT_MAX_REGISTRIES     64
#define AT_REGISTRY_MAX       253
#define AT_LOGIN_MAX          16384 /* of a password, which can be a whole file */

enum at_msg_type {
    /* Session: handled by session.h, never seen by the application. */
    AT_MSG_HELLO     = 0x0100, /* peer -> master */
    AT_MSG_WELCOME   = 0x0101, /* master -> peer */
    AT_MSG_REJECT    = 0x0102, /* master -> peer */
    AT_MSG_NEW_LIST  = 0x0103, /* master -> peer: an at_master_list, when the masters have changed */
    AT_MSG_APP_FIRST = 0x0200,
    /* Workers */
    AT_MSG_NODE_REPORT = 0x0200, /* worker -> master, after every connect */
    AT_MSG_TASK_START  = 0x0201, /* master -> worker: an at_task_proof */
    AT_MSG_TASK_STOP   = 0x0202, /* manager -> master -> worker */
    AT_MSG_TASK_STATUS = 0x0203, /* worker -> master */
    AT_MSG_TASK_FORGET = 0x0204, /* master -> worker: its end is recorded; an at_task_ref */
    /* Logins for registries. A worker asks for the one that a
     * task's image takes, with any request ID; the answer has the same. */
    AT_MSG_LOGIN_GET     = 0x0205, /* worker -> master: an at_task_ref */
    AT_MSG_LOGIN         = 0x0206, /* and back: an at_login; without a username if there is none */
    AT_MSG_LOGIN_CHECK   = 0x0207, /* master -> worker: an at_login; does it work? */
    AT_MSG_LOGIN_CHECKED = 0x0208, /* and back: an at_master_result */
    /* What a worker has that the masters do not know, if they have lost everything: it sends all
     * its tasks, and then its report again. */
    AT_MSG_RECORDS     = 0x0209, /* master -> worker (empty) */
    AT_MSG_TASK_RECORD = 0x020a, /* worker -> master: an at_task_proof, without what may be secret */
    /* After a recovery: the worker's tasks have been taken over, and its node is up. It forgets
     * the instance it came from. Empty. */
    AT_MSG_JOINED = 0x020b, /* master -> worker */
    /* The blocks that a worker keeps, in case all masters are lost: see docs/recovery.md. An
     * at_block_set: master -> worker, all of them, after WELCOME and whenever one is added; and
     * worker -> master after WELCOME, while it comes from an instance before, so that the master
     * learns those that it did not have. */
    AT_MSG_BLOCK_SET = 0x020c,
    /* Managers */
    AT_MSG_CLAIM        = 0x0300, /* manager -> master */
    AT_MSG_CLAIM_RESULT = 0x0301, /* master -> manager */
    /* After WATCH (empty) the master sends every node and task, then SYNCED,
     * then each change as it happens. */
    AT_MSG_WATCH  = 0x0302,
    AT_MSG_NODE   = 0x0303, /* an at_node_info */
    AT_MSG_TASK   = 0x0304, /* an at_task_info */
    AT_MSG_SYNCED = 0x0305,
    /* An at_document, for the manager that it is named after: what it should
     * do. Sent after WATCH, if there is one, and whenever it changes. A
     * manager may send DOCUMENT_SET for its own, and LOGS for its own tasks. */
    AT_MSG_DOCUMENT = 0x0306,
    /* An at_task_ref: the manager knows how its task has ended, so the
     * master may forget that. Until then the master keeps it. */
    AT_MSG_TASK_SEEN = 0x0307, /* manager -> master */
    /* An at_recovery_state, for a cluster that was recovered: before SYNCED,
     * and whenever it changes. See docs/recovery.md. */
    AT_MSG_RECOVERY = 0x0309, /* master -> manager */
    /* An at_manager_status: whether a manager is connected to the leader, away,
     * or removed by an admin. Every manager that the cluster knows before
     * SYNCED, and again whenever one connects, disconnects or is removed. */
    AT_MSG_MANAGER_STATUS = 0x030a, /* master -> manager */
    /* An at_document, named after the manager: what it says of itself, for
     * the admins' web page. The leader keeps the last one while it leads.
     * See docs/managers.md. */
    AT_MSG_STATUS_SET = 0x030b, /* manager -> master */
    /* Admins */
    AT_MSG_MASTERS        = 0x0400, /* admin -> master (empty), and an at_master_list back */
    AT_MSG_MASTER_REMOVE  = 0x0401, /* admin -> master: an at_document without data, named after the master */
    AT_MSG_MASTER_RESULT  = 0x0402, /* master -> admin, once it is done or has failed */
    AT_MSG_DOCUMENT_SET   = 0x0403, /* admin -> master: an at_document; and back (empty), once it is stored */
    AT_MSG_DOCUMENT_GET   = 0x0404, /* admin -> master: an at_document without data; and the whole one back */
    AT_MSG_MANAGER        = 0x0405, /* admin -> master: an at_document without data; and an at_master_result
                                * back: whether the manager with that name is connected */
    AT_MSG_LOGS           = 0x0406, /* admin -> master -> worker: an at_log_request */
    AT_MSG_LOG            = 0x0407, /* worker -> master -> admin: an at_log_lines, with the request ID of AT_MSG_LOGS */
    AT_MSG_LOGIN_SET      = 0x0408, /* admin -> master: an at_login, or one without a username to remove it;
                                * and an at_master_result back */
    AT_MSG_MANAGERS       = 0x040a, /* admin -> master (empty), and an at_manager_list back */
    AT_MSG_MANAGER_REMOVE = 0x040b, /* admin -> master: an at_document without data; and an at_master_result
                                * back: how many tasks are being stopped, or why it was refused */
    AT_MSG_BLOCK          = 0x040c, /* admin -> master: an at_block_set of one block, which the admin
                                * signed; and an at_master_result back */
    AT_MSG_BLOCKS         = 0x040d, /* admin -> master (empty), and an at_block_list back */
    AT_MSG_NODE_REMOVE    = 0x040e, /* admin -> master: an at_document without data, named after the node;
                                     * and an at_master_result back */
    /* Recovering a cluster whose masters are lost: see docs/recovery.md. */
    AT_MSG_CENSUS    = 0x040f, /* admin -> master (empty), and an at_census back */
    AT_MSG_RECOVER   = 0x0410, /* admin -> master: an at_recover; and an at_master_result back */
    AT_MSG_RECOVERED = 0x0411, /* admin -> master (empty): claims may be made again; and an
                                * at_master_result back */
    /* A node that is unverified: its worker cannot show that its containers come from this
     * cluster. An at_document without data, named after the node. */
    AT_MSG_NODE_CONTAINERS = 0x0412, /* admin -> master; and an at_trust_list back */
    AT_MSG_NODE_TRUST      = 0x0413, /* admin -> master: take them over; and an at_master_result back */
    /* A task that a person runs, as the owner AT_ADMIN_OWNER: an at_execute. Its
     * claim is decided as any claim is, and only the admin that sent it is told,
     * with an at_claim_result. */
    AT_MSG_EXECUTE        = 0x0414, /* admin -> master */
    AT_MSG_EXECUTE_RESULT = 0x0415, /* and back */
    /* The accounts of the web page: see docs/web.md. */
    AT_MSG_ACCOUNT_SET = 0x0416, /* admin -> master: an at_document named after the account, with its
                                  * scrambled password; without data to remove it. An at_master_result back */
    AT_MSG_ACCOUNTS    = 0x0417, /* admin -> master (empty); and an at_document back: the names, one on each line */
    /* Masters */
    AT_MSG_RAFT = 0x0500, /* an at_raft_message */
    AT_MSG_KEY  = 0x0501, /* the leader -> the others: the key of the logins */
    AT_MSG_JOIN = 0x0502, /* a master without a journal -> master: an at_join, again and again; see docs/setup.md */
    /* A master whose API address has changed -> master: an at_master_api, again and again
     * until its record says so. */
    AT_MSG_MASTER_API = 0x0503,
    /* Upgrading: see docs/upgrade.md. A program is fetched
     * piece by piece, by whoever is told of it. */
    AT_MSG_UPGRADE        = 0x0600, /* admin -> master, and master -> server: an at_program */
    AT_MSG_UPGRADE_RESULT = 0x0601, /* back, an at_master_result: the master has it; or why not */
    AT_MSG_PIECE_GET      = 0x0602, /* an at_piece without data */
    AT_MSG_PIECE          = 0x0603, /* and the whole one back */
    AT_MSG_SERVERS        = 0x0604  /* admin -> master (empty), and an at_server_list back */
};

/* ---- session ---- */

/* An admin is a person's tool: it is never fenced, the tasks that it runs
 * (AT_MSG_EXECUTE) belong to the owner AT_ADMIN_OWNER, which is not a manager,
 * and it may stop any task. */
enum at_role {
    AT_ROLE_WORKER  = 1,
    AT_ROLE_MANAGER = 2,
    AT_ROLE_ADMIN   = 3,
    AT_ROLE_MASTER  = 4
};

#define AT_ADMIN_OWNER "cli"

/* Documents whose name starts like this are the masters' own. */
#define AT_RESERVED "atlas."

/* The one with the logins for registries, encrypted. */
#define AT_LOGINS_DOCUMENT "atlas.logins"

/* The one with the accounts of the web page: JSON, each name with its
 * scrambled password. */
#define AT_ACCOUNTS_DOCUMENT "atlas.accounts"

/* A program, such as this one. */
typedef struct {
    const char    *release;  /* "0.6.0"; or "" if not known */
    const char    *platform; /* "linux-amd64" */
    uint8_t        hash[AT_HASH];
    uint64_t       made;             /* when it was signed, in seconds; 0 if it was not */
    uint16_t       state;            /* the newest version of what masters save that it knows */
    uint16_t       protocol, oldest; /* the languages it speaks; these and the rest not in HELLO */
    uint16_t       state_oldest;
    uint32_t       size;
    const uint8_t *signature; /* of all of the above, by the CA */
    uint32_t       signature_len;
} at_program;

enum at_master_status {
    AT_MASTER_DOWN,
    AT_MASTER_UP,
    AT_MASTER_LEADER
};

typedef struct {
    const char *id, *addr;
    const char *api;    /* where managers reach it: see docs/managers.md */
    uint8_t     voter;  /* 0 = still catching up */
    uint8_t     status; /* enum at_master_status; not used in Raft's log */
} at_master;

/* A cluster goes on as a new instance: signed with the CA's key. See
 * docs/recovery.md. */
typedef struct {
    const char    *cluster;
    uint64_t       generation; /* 1 or higher */
    uint64_t       instance, previous;
    uint8_t        blocks[AT_HASH]; /* the hash of the block history it starts from */
    uint64_t       made;            /* in seconds; only for people */
    const uint8_t *signature;
    uint32_t       signature_len;
} at_recovery;

/* The statements of an instance, one for each generation from 1 on. */
typedef struct {
    at_recovery *statements;
    uint32_t     n;
} at_chain;

/* ---- blocked certificates ---- */

/* Blocks the certificates for an ID, or undoes that, as an admin signs it with
 * their own key: see docs/security.md and docs/recovery.md. Times are in
 * seconds since 1970. */
typedef struct {
    const char    *cluster;
    const char    *id;
    uint8_t        blocked;        /* 0: not any more */
    uint64_t       until;          /* those made up to then; 0 to unblock */
    uint64_t       at;             /* when, by the admin's clock */
    uint8_t        admin[AT_HASH]; /* the hash of the admin's certificate */
    const uint8_t *signature;
    uint32_t       signature_len;
} at_block;

/* A certificate, in DER. */
typedef struct {
    const uint8_t *data;
    uint32_t       len;
} at_cert;

/* Blocks, with the certificates of the admins who signed them. */
typedef struct {
    at_block *blocks;
    uint32_t  nblocks;
    at_cert  *certs;
    uint32_t  ncerts;
} at_block_set;

/* A block as people see it. */
typedef struct {
    const char *id;
    uint8_t     blocked;
    uint64_t    until;   /* for those that are undone, as it was */
    const char *by;      /* the admin who did this, as in their certificate */
    uint64_t    by_made; /* when that certificate was made */
    uint64_t    at;
} at_block_info;

typedef struct {
    at_block_info *blocks; /* in order; for each ID the last one counts */
    uint32_t       nblocks;
} at_block_list;

/* How a master keeps a block. */
typedef struct {
    at_block_info info;
    at_block      block;
    uint32_t      cert; /* which of the certificates that are kept with it */
} at_saved_block;

typedef struct {
    uint8_t     role;
    const char *id;
    uint64_t    epoch;   /* 0 = new instance, take over; else resume this epoch */
    uint8_t     standby; /* do not take over while another instance is connected */
    uint16_t    version; /* the language to speak; 0 = AT_PROTOCOL_VERSION */
    at_program  program; /* what is running */
    /* The instance of the cluster that the peer belongs to, or 0, with its
     * chain; and the one it came from, until its tasks have been taken over, or
     * 0. */
    uint64_t     instance, generation, from;
    at_recovery *chain;
    uint32_t     nchain;
    uint32_t     containers; /* worker: how many Atlas containers it has */
    uint8_t      recover;    /* admin: to recover the cluster; a master that does not lead accepts it */
    /* Worker: whether this hello brings the blocks it keeps, which it does
     * once it has heard that no master leads; and those blocks, if it keeps
     * any. Only such a hello counts for a recovery. */
    uint8_t      with_blocks;
    at_block_set blocks;
} at_hello;

typedef struct {
    uint64_t     epoch;
    uint16_t     state;      /* as that of a program */
    uint64_t     instance;   /* of the cluster; 0 = it keeps none, as a master that is not a cluster's */
    uint64_t     generation; /* how many recoveries it has had */
    at_recovery *chain;      /* one statement for each of those, in order */
    uint32_t     nchain;
    at_master   *masters; /* of the cluster, which the peer should keep trying */
    uint32_t     nmasters;
} at_welcome;

enum at_reject_code {
    AT_REJECT_NOT_LEADER = 1, /* retry, at `leader` if it is known */
    AT_REJECT_FENCED,         /* this and the next two are final */
    AT_REJECT_VERSION,
    AT_REJECT_DENIED,
    AT_REJECT_BUSY,    /* another instance is connected; retry, if standing by */
    AT_REJECT_REMOVED, /* to a master: it was removed from the cluster */
    AT_REJECT_REPLACED /* the manager API only: the same instance subscribed again; not final */
};

typedef struct {
    uint8_t     code;
    const char *leader; /* address, may be ""; if busy, the other instance's, without a port */
    const char *message;
} at_reject;

/* ---- tasks ---- */

typedef struct {
    uint32_t cpu_milli; /* 1000 = one CPU; a task needs at least 1 */
    uint64_t memory;    /* bytes; a task needs at least AT_MIN_MEMORY */
} at_resources;

enum at_port_protocol {
    AT_TCP = 0,
    AT_UDP = 1
};

typedef struct {
    uint16_t host, container;
    uint8_t  protocol;
    uint8_t  local; /* only this machine can reach it */
} at_port;

/* A volume is a file or directory of a node that the node offers, by name. A
 * mount makes it visible in a container. */
typedef struct {
    const char *volume;
    const char *path; /* in the container */
    uint8_t     read_only;
} at_mount;

/* A task ID is unique within the manager that owns the task, and is never
 * reused: a restarted task is a new task. */
typedef struct {
    const char *owner;
    const char *id;
} at_task_ref;

typedef struct {
    const char  *id;
    const char  *group; /* e.g. the service it belongs to; may be "" */
    const char  *image;
    at_resources resources;
    const char **args;
    const char **env; /* "NAME=value" */
    at_port     *ports;
    at_mount    *mounts;
    uint32_t     nargs, nenv, nports, nmounts;
    uint32_t     stop_ms; /* how long it gets to stop before it is killed; 0 = the default */

    /* The health check: a command that succeeds in the container if it works. */
    const char **check;
    uint32_t     ncheck;   /* 0 = none */
    uint32_t     check_ms; /* how often, and how long it may take */
    uint32_t     grace_ms; /* until the first success, failures do not count for this long */
} at_task;

/* See at_task_transition in state.h. */
enum at_task_state {
    AT_TASK_CLAIMED = 1, /* resources reserved */
    AT_TASK_STARTING,    /* the worker is pulling or creating the container */
    AT_TASK_RUNNING,
    AT_TASK_EXITED, /* ran and ended; see exit_code */
    AT_TASK_FAILED, /* never ran, e.g. the image pull failed */
    AT_TASK_LOST    /* its node was declared lost, or its container vanished */
};

enum at_health {
    AT_HEALTH_UNCHECKED,
    AT_HEALTH_UNKNOWN, /* it has a check, with no outcome yet */
    AT_HEALTH_GOOD,
    AT_HEALTH_BAD
};

typedef struct {
    at_task_ref task;
    uint8_t     state;
    int32_t     exit_code;
    const char *message;
    uint8_t     health; /* enum at_health; what it was last, if the task has ended */
} at_task_status;

typedef struct {
    const char     *os, *arch; /* "linux", "amd64" */
    at_resources    total;
    at_task_status *tasks; /* every Atlas container on the node */
    uint32_t        ntasks;
    const char    **volumes;
    uint32_t        nvolumes;
    const char     *address;    /* where others reach it, without a port; or "" */
    const char    **attributes; /* "name=value", as its settings say; see at_attribute_valid */
    uint32_t        nattributes;
} at_node_report;

typedef struct {
    const char *owner;
    at_task     task;
} at_task_start;

/* A task with the proof that a master of this cluster gave it to the node: see docs/recovery.md.
 * The master signs the task as a container's label has it, without the arguments, the
 * environment and the health check; the node and the cluster are signed, not sent. In
 * TASK_START the task is whole, in TASK_RECORD it is what is signed. */
typedef struct {
    at_task_start  start;
    uint64_t       instance; /* that of the master that signed it */
    at_cert        master;   /* its certificate; empty, with no signature, without TLS */
    const uint8_t *signature;
    uint32_t       signature_len;
} at_task_proof;

/* R_ADOPT: a task that a worker has, which is taken over after a recovery. */
typedef struct {
    at_task_start start;
    const char   *by;      /* the master that signed its proof; "" if an admin trusted the node */
    uint64_t      by_made; /* when the certificate of that master was made */
} at_adopt;

/* What trusting an unverified node would take over. */
typedef struct {
    const char    *why; /* "", or why the node cannot be trusted */
    at_task_start *tasks;
    uint32_t       ntasks;
    uint32_t       others; /* containers that do not say which task they are */
} at_trust_list;

/* ---- claims ---- */

typedef struct {
    const char *node;
    at_task     task;
} at_placement;

enum at_condition_kind {
    AT_IF_GROUP_ABSENT = 1 /* no task of mine in `group` is on `node` */
};

typedef struct {
    uint8_t     kind;
    const char *node;
    const char *group;
} at_condition;

/* All or nothing. */
typedef struct {
    uint64_t      seq; /* unique within the epoch; resend the same one to retry */
    at_placement *placements;
    at_condition *conditions;
    uint32_t      nplacements, nconditions;
} at_claim;

/* A task that a person runs: one, on the node that they chose. */
typedef struct {
    uint64_t     seq; /* not 0; resend the same one to retry */
    at_placement placement;
} at_execute;

enum at_claim_code {
    AT_CLAIM_ACCEPTED = 0,
    AT_CLAIM_NO_FIT,       /* not enough resources */
    AT_CLAIM_UNKNOWN_NODE, /* no such node, or it is lost */
    AT_CLAIM_DUPLICATE,    /* the task ID is in use */
    AT_CLAIM_CONDITION,    /* a condition did not hold */
    AT_CLAIM_QUOTA,
    AT_CLAIM_FENCED,
    AT_CLAIM_NO_VOLUME,  /* the node does not have a volume that the task needs */
    AT_CLAIM_PORT_TAKEN, /* a port of the node is */
    AT_CLAIM_UNSEEN,     /* see TASK_SEEN: too many tasks wait for that */
    AT_CLAIM_RECOVERING, /* the cluster is being recovered: claim again once that is done */
    AT_CLAIM_CODES
};

typedef struct {
    uint64_t    seq;
    uint64_t    revision; /* cluster state this was decided against */
    uint8_t     code;
    uint32_t    index; /* the placement or condition that failed */
    const char *message;
} at_claim_result;

/* ---- watching ---- */

enum at_node_status {
    AT_NODE_UP = 1,
    AT_NODE_DOWN,      /* disconnected; its tasks may still be running */
    AT_NODE_LOST,      /* disconnected for too long; its tasks are lost */
    AT_NODE_REMOVED,   /* a person said that it is gone; its tasks are lost. If it comes back, it is up again */
    AT_NODE_UNVERIFIED /* after a recovery, its worker cannot show where its containers come from; it waits
                        * for an admin. Its tasks are not lost */
};

typedef struct {
    uint16_t port;
    uint8_t  protocol; /* enum at_port_protocol */
} at_taken_port;

typedef struct {
    uint64_t       revision;
    const char    *id;
    uint8_t        status;
    const char    *os, *arch;
    at_resources   total, used;
    const char   **volumes;
    uint32_t       nvolumes;
    at_taken_port *ports; /* that tasks have */
    uint32_t       nports;
    const char    *address;    /* as in the report */
    const char   **attributes; /* as in the report */
    uint32_t       nattributes;
} at_node_info;

typedef struct {
    uint64_t       revision;
    at_task_status status;
    const char    *group, *node, *image;
    at_resources   resources;
    uint8_t        stopping; /* its manager wants it stopped */
    at_port       *ports;
    uint32_t       nports;
    uint8_t        doubtful;   /* it was taken over with the proof of a master whose certificate was blocked later: see docs/recovery.md */
    uint8_t        taken_over; /* a recovery took it over from a worker */
} at_task_info;

typedef struct {
    uint64_t revision;
} at_synced;

typedef struct {
    uint64_t generation; /* how many recoveries the cluster has had: 1 or more */
    uint8_t  recovering; /* claims are refused until an admin says that it is done */
} at_recovery_state;

/* ---- masters ---- */

typedef struct {
    uint64_t   cluster; /* a random number that identifies it */
    at_master *masters;
    uint32_t   nmasters;
} at_master_list;

/* A master that has no journal asks to take part. */
typedef struct {
    uint64_t    instance; /* of the cluster that it belonged to, from its cluster.json; or 0 */
    const char *addr;     /* where the other masters reach it; or "": at the address that it
                           * connects from, at this port */
    uint16_t    port;
    const char *api; /* where managers reach it */
} at_join;

/* A master whose record has another API address than it now has. */
typedef struct {
    const char *api;
} at_master_api;

typedef struct {
    uint8_t     ok;
    const char *message;
} at_master_result;

/* ---- Raft: see docs/raft.md ---- */

enum at_raft_message_kind {
    AT_RAFT_ASK = 1, /* would you vote for me? */
    AT_RAFT_ASK_REPLY,
    AT_RAFT_VOTE,
    AT_RAFT_VOTE_REPLY,
    AT_RAFT_APPEND,
    AT_RAFT_APPEND_REPLY,
    AT_RAFT_SNAPSHOT,
    AT_RAFT_SNAPSHOT_REPLY
};

enum at_entry_kind {
    AT_ENTRY_RECORD = 1,
    AT_ENTRY_EMPTY,
    AT_ENTRY_MASTERS /* an at_master_list */
};

typedef struct {
    uint64_t       term;
    uint8_t        kind; /* enum at_entry_kind */
    const uint8_t *data;
    uint32_t       len;
} at_entry;

/* After decoding, data points into the message that was decoded. */
typedef struct {
    uint8_t        kind; /* enum at_raft_message_kind */
    const char    *to;
    uint64_t       cluster; /* 0 = not known yet */
    uint64_t       term;
    uint64_t       index, log_term; /* ask, vote: the sender's last entry. Append: the entry before
                                  * these. Snapshot: the last entry in it. Replies: index is the
                                  * last one that matches or, if not ok, the one that does not */
    uint64_t       commit;          /* append: the last committed entry */
    uint64_t       offset;          /* snapshot: where the data goes. Its reply: how much has arrived.
                                  * Append's reply, if not ok: try after this entry */
    uint64_t       total;           /* snapshot: its size */
    uint8_t        ok;              /* replies */
    uint8_t        voter;           /* append, snapshot: the receiver has a vote */
    at_entry      *entries;         /* append */
    uint32_t       nentries;
    const uint8_t *data; /* snapshot */
    uint32_t       len;
} at_raft_message;

/* ---- saved state ---- */

/* A task as the master's snapshots hold it. */
typedef struct {
    at_task_start start;
    const char   *node;
    uint8_t       state;
    int32_t       exit_code;
    const char   *message;
    uint64_t      epoch, seq, ended;
    uint8_t       stop, health, unseen;
    const char   *by; /* see at_adopt; "" if there was no proof */
    uint64_t      by_made;
    uint8_t       taken_over;
} at_saved_task;

/* Text for a manager, which the masters keep without knowing what it means. */
typedef struct {
    const char    *name; /* the manager's ID */
    const uint8_t *data;
    uint32_t       len; /* 0 = there is none */
} at_document;

/* What a registry wants to know before it gives us images: a username and
 * a password; or a key with which the masters ask for a password that lasts
 * a while (docs/security.md). */
enum at_login_kind {
    AT_LOGIN_PASSWORD,
    AT_LOGIN_AWS /* username: the access key's ID; password: its secret */
};

typedef struct {
    const char *registry; /* "ghcr.io" */
    const char *username; /* or "", for none */
    const char *password;
    uint8_t     kind; /* enum at_login_kind */
} at_login;

/* Asks for the last lines that a task has written. */
typedef struct {
    at_task_ref task;
    uint32_t    lines;
} at_log_request;

typedef struct {
    uint8_t        ok;
    const uint8_t *data; /* the lines; or what went wrong */
    uint32_t       len;
} at_log_lines;

/* ---- recovering ---- */

/* What a worker's instance has to do with the one that a recovery would follow. */
enum at_reported {
    AT_REPORTED_ON_CHAIN = 1, /* it is on its chain: its containers are taken over */
    AT_REPORTED_NONE,         /* it has no instance */
    AT_REPORTED_OTHER         /* it is not on that chain, or its chain is not valid */
};

typedef struct {
    const char *node;
    uint64_t    instance, generation;
    uint32_t    containers;
    uint8_t     reported; /* enum at_reported */
} at_census_worker;

enum at_census_state {
    AT_CENSUS_LOST = 1,  /* no master leads: it listens to workers */
    AT_CENSUS_FOLLOWS,   /* another master leads */
    AT_CENSUS_LEADS,     /* it leads, and is not recovering */
    AT_CENSUS_RECOVERING /* it leads an instance that is being recovered */
};

/* What a master knows that matters for a recovery. */
typedef struct {
    uint8_t     state;                /* enum at_census_state */
    const char *leader;               /* FOLLOWS: the leader's address, or "" */
    uint8_t     journal;              /* it has one */
    uint64_t    instance, generation; /* of what it leads, or of its journal; 0 */
    /* LOST: the instance that a recovery would follow, and how many
     * recoveries it has had; or 0, and why not. */
    uint64_t          follow, follow_generation;
    const char       *why;
    const char      **missing; /* the nodes in its journal that have not reported */
    uint32_t          nmissing;
    at_census_worker *workers;
    uint32_t          nworkers;
    /* LOST: the blocks that a recovery would start from, and how many
     * records that were valid it was made of. */
    at_block_set history;
    uint32_t     records;
} at_census;

/* A recovery: the statement, and the block history whose hash it has. */
typedef struct {
    at_recovery  statement;
    at_block_set history;
} at_recover;

/* What the masters record of a recovery. */
typedef struct {
    at_chain     chain;
    at_block_set history;
} at_recovered;

/* ---- managers ---- */

/* What the leader knows of a manager. */
enum at_manager_state {
    AT_MANAGER_AWAY,      /* not connected to the leader */
    AT_MANAGER_CONNECTED, /* to the leader */
    AT_MANAGER_REMOVED,   /* by an admin, and not connected since */
};

typedef struct {
    const char *id;
    uint8_t     status; /* an at_manager_state */
} at_manager_status;

typedef struct {
    const char  *id;
    uint8_t      connected;
    uint32_t     ntasks; /* that have not ended */
    at_resources used;   /* by those */
} at_manager_info;

typedef struct {
    at_manager_info *managers;
    uint32_t         nmanagers;
} at_manager_list;

/* ---- upgrading ---- */

typedef struct {
    uint8_t        hash[AT_HASH]; /* of the program */
    uint32_t       offset;
    const uint8_t *data;
    uint32_t       len;
} at_piece;

enum at_server_state {
    AT_SERVER_DONE,  /* it has the right program */
    AT_SERVER_WAITS, /* for its turn */
    AT_SERVER_BUSY,
    AT_SERVER_AWAY, /* not connected */
    AT_SERVER_OTHER /* it has a program that we have no replacement for */
};

typedef struct {
    uint8_t     role;
    const char *id;
    const char *process;            /* the number of a manager's process; or "" */
    const char *address;            /* where a manager's process is; or "" */
    const char *release, *platform; /* or "" */
    uint8_t     state;              /* enum at_server_state */
} at_server_info;

typedef struct {
    const char     *stopped; /* why the upgrade does not go on, or "" */
    at_server_info *servers;
    uint32_t        nservers;
} at_server_list;

/* ---- encoding ---- */

/* Zero-initialize. Reusable: encoding overwrites it. */
typedef struct {
    uint8_t *data;
    size_t   len, cap;
} at_buf;

void at_buf_free(at_buf *b);

/* Owns everything a decoded message points to. Zero-initialize. */
typedef struct {
    struct at_arena_block *blocks;
} at_arena;

void at_arena_free(at_arena *a);

int at_id_valid(const char *id);
int at_attribute_valid(const char *pair);
int at_registry_valid(const char *name);

/* Both return AT_OK or an error. A failed decode may leave memory in the arena,
 * so free it either way. */
#define AT_DECLARE_MESSAGE(name)                           \
    int at_encode_##name(at_buf *out, const at_##name *m); \
    int at_decode_##name(at_arena *a, const void *data, size_t len, at_##name *m);

AT_DECLARE_MESSAGE(hello)
AT_DECLARE_MESSAGE(welcome)
AT_DECLARE_MESSAGE(reject)
AT_DECLARE_MESSAGE(node_report)
AT_DECLARE_MESSAGE(task_start)
AT_DECLARE_MESSAGE(task_proof)
AT_DECLARE_MESSAGE(adopt)
AT_DECLARE_MESSAGE(trust_list)
AT_DECLARE_MESSAGE(task_ref)
AT_DECLARE_MESSAGE(task_status)
AT_DECLARE_MESSAGE(claim)
AT_DECLARE_MESSAGE(claim_result)
AT_DECLARE_MESSAGE(execute)
AT_DECLARE_MESSAGE(node_info)
AT_DECLARE_MESSAGE(task_info)
AT_DECLARE_MESSAGE(synced)
AT_DECLARE_MESSAGE(recovery_state)
AT_DECLARE_MESSAGE(saved_task)
AT_DECLARE_MESSAGE(master_list)
AT_DECLARE_MESSAGE(join)
AT_DECLARE_MESSAGE(master_api)
AT_DECLARE_MESSAGE(master_result)
AT_DECLARE_MESSAGE(raft_message)
AT_DECLARE_MESSAGE(document)
AT_DECLARE_MESSAGE(log_request)
AT_DECLARE_MESSAGE(log_lines)
AT_DECLARE_MESSAGE(program)
AT_DECLARE_MESSAGE(recovery)
AT_DECLARE_MESSAGE(chain)
AT_DECLARE_MESSAGE(census)
AT_DECLARE_MESSAGE(recover)
AT_DECLARE_MESSAGE(recovered)
AT_DECLARE_MESSAGE(piece)
AT_DECLARE_MESSAGE(server_list)
AT_DECLARE_MESSAGE(manager_list)
AT_DECLARE_MESSAGE(manager_status)
AT_DECLARE_MESSAGE(block)
AT_DECLARE_MESSAGE(block_set)
AT_DECLARE_MESSAGE(block_list)
AT_DECLARE_MESSAGE(saved_block)
AT_DECLARE_MESSAGE(login)

#endif
