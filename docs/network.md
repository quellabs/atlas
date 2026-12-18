# Network

Three layers, each with its own header:

| Layer | Header | Knows about |
|---|---|---|
| Transport | `atlas/net.h` | Connections and frames |
| Session | `atlas/session.h` | Who is at the other end |
| Messages | `atlas/msg.h` | What is said |

Everyone connects to the master; the master connects to nobody but other masters, and to Amazon's
API for the passwords of its registry, if a login for it is one of Amazon's keys
([security.md](security.md#logins-for-registries)).
Workers can be behind a firewall that lets nothing in.

## Transport

TCP, carrying frames. All numbers are big-endian.

```
 0        4      6      8                 16
 +--------+------+------+------------------+-----------
 | length | type | flags|    request ID    | payload ...
 +--------+------+------+------------------+-----------
```

The payload is at most 1 MiB. Types below `0x0100` are the transport's own.

- **Silence is noticed.** A side that has sent nothing for 5 seconds sends a ping;
  a side that has heard nothing for 15 closes the connection. There is no reply
  to a ping: both sides send their own.
- **Slow readers are dropped.** A peer that lets 8 MiB pile up is disconnected,
  rather than letting it use up the memory of the master. Reconnecting gives it
  the state afresh, so nothing is lost.
- **Reading can be paused**, which makes TCP slow the sender down.
- **Callbacks are predictable.** Sending and closing never call back directly, and
  every connection's close is reported exactly once.

Reconnecting waits a random time, up to a limit that doubles from half a second to
5 seconds, or 2 between masters. The randomness keeps a thousand workers from returning
all at once; the limit is low so that a new leader hears from them before it declares
their nodes lost.

With certificates, TLS comes between TCP and the frames. See
[security.md](security.md).

## Sessions

```
   peer                              master
    | ---- HELLO  role, ID, epoch, instance of the cluster ----> |
    | <--- WELCOME  epoch, instance of the cluster, chain, masters |
    |  or  REJECT   reason ------------ |
```

HELLO starts with a fixed number and the protocol version, so that a mismatch is
recognized whatever else changes. A peer may be a version behind the master or ahead of
it: see [upgrade.md](upgrade.md#versions).

Reasons for REJECT:

| Reason | What the peer does |
|---|---|
| Not the leader | Connects to the leader, whose address it may have been told |
| Fenced: a newer instance has the ID | Stops, or stands by |
| Busy: another instance is connected, and this one stands by. It is told where that is | Tries again later |
| Wrong version | Tries again in an older version, if it knows one, or else stops |
| Denied: the certificate is for another role or ID | Stops |
| Removed: to a master that was removed from the cluster. The leader says so; see [raft.md](raft.md) | Takes no part any more; its API answers `410 removed` |

The roles are worker, admin (the `atlas` command) and master. A manager does not use sessions: it
uses the master's [API](managers.md), and a session with the role manager is refused. A supervisor
is not upgraded over a session either, but on a path of the API of its own
([upgrade.md](upgrade.md#who-is-upgraded)).

HELLO does not name the cluster. With certificates, both ends have the same CA, which names it:
one of another cluster does not get past TLS. Without them, every program is of the cluster `atlas`.

A worker keeps in `cluster.json` which instance of the cluster it belongs to; a manager checks the
same through the API, see [recovery](recovery.md#managers-that-use-the-api). After WELCOME the worker
checks that the master leads that instance, or one that follows it after a
[recovery](recovery.md#accepting-a-master). If not, it closes the connection, logs why once, and tries
the other masters, as after a lost connection.

Only a master that passed that check is believed about the masters of the cluster. Its list replaces
the one in `cluster.json`, and the part tries those masters from then on, with the ones in its own
settings. When the masters change, the leader sends `NEW_LIST` to everyone it has accepted. See
[setup.md](setup.md#finding-the-masters).

## Messages

| From | To | Messages |
|---|---|---|
| Worker | Master | `NODE_REPORT` after every connect: the node, and all its containers. `TASK_STATUS` when one changes. `LOGIN_GET`: the login for this task's image. `TASK_RECORD`: a task that it has |
| Master | Worker | `RECORDS`: what do you have? `TASK_START`, `TASK_STOP`, and `TASK_FORGET`: the end of this task is on record. `LOGIN`. `LOGIN_CHECK`: does this login work? `LOGIN_CHECKED` comes back |
| Admin | Master | `WATCH`, `EXECUTE` (one task, on the node that the admin chose), `TASK_STOP` and `LOGS`, for what people run, and `MASTERS`, `MASTER_REMOVE`, `DOCUMENT_SET`, `DOCUMENT_GET`, `SECRET_SET`, `LOGIN_SET`, `MANAGER` (is it connected?), `MANAGERS`, `MANAGER_REMOVE`, `NODE_REMOVE`, `BLOCK`, `BLOCKS` and `LOGS`, which the master passes on to a worker, and whose answer, `LOG`, comes back |
| Master | Admin | After `WATCH`: a `NODE` (with what it has left) and a `TASK` for everything there is, a `MANAGER_STATUS` for every manager (connected to the leader, away, or removed), then `RECOVERY` if the cluster was [recovered](recovery.md#what-managers-are-told), `SYNCED`, then every change as it happens. `EXECUTE_RESULT`, only to the admin that sent `EXECUTE`, and the answers to the rest |
| Any | Master, or back | `UPGRADE`, `UPGRADE_RESULT`, `PIECE_GET` and `PIECE`: a new program, and fetching it. `SERVERS`: which server has which. See [upgrade.md](upgrade.md) |
| Master | Master | `RAFT`. See [raft.md](raft.md). `KEY`: the key of the [logins](security.md#logins-for-registries). `JOIN`: a master without a journal asks to take part, see [setup.md](setup.md#masters); one that does not lead sends it on to the leader with `REJECT` |

Each message has one function that both encodes and decodes it, so the two cannot
drift apart. Decoding rejects anything malformed, out of range or left over: a
message that decodes is valid. The decoders are fuzzed.
