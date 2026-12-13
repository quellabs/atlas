# Writing a manager

A manager is a program that decides what runs on the cluster, and where. It can be written in any
language: it reads lines of JSON from its standard input, and prints lines of JSON. Nothing else is
needed, no library either.

```
atlas manager batch -- python batch.py
```

This starts `python batch.py` as the manager `batch`. Atlas connects it to the cluster, finds the
leader, and connects again when that is needed. A complete example, which runs jobs until all are
done, is [examples/batch.py](../examples/batch.py).

To see what a manager is told:

```
atlas dev                                  # leave this running
atlas manager look -- python -c "import sys; [sys.stderr.write(l) for l in sys.stdin]"
```

## What a manager does

1. It reads lines until `ready`. Then it knows everything there is.
2. It **claims** a place for its tasks: "this task, on that node". The first valid claim wins. If
   someone else was first, it chooses again.
3. It reads on: what becomes of its tasks, and everything else that changes.
4. When a task has ended, and it has stored what it wants to know of that, it says that it has
   **seen** it.

A task never starts again by itself. What to do when one ends, is up to the manager.

## What it is told

Each line is an object with one key.

| Line | |
|---|---|
| `{"start": {"id": "batch", "cluster": "atlas"}}` | Forget everything: all of it follows. This is the first line, and it comes again after a lost connection |
| `{"node": {...}}` | A node, as it is now |
| `{"task": {...}}` | A task, as it is now; also those of other managers |
| `{"document": "..."}` | Its [document](state.md#documents), if it has one |
| `{"secret": "..."}` | Its secret, if it has one |
| `{"recovery": {"generation": 2, "state": "recovering"}}` | Only in a cluster that was [recovered](recovery.md): whether claims are refused until an admin says that it is done (`recovering`), or not any more (`done`). It comes before `ready`, and again when it changes |
| `{"ready": {}}` | That was everything. From here on, what changes |
| `{"claim": {...}}` | The answer to a claim |
| `{"log": {"task": "job-1", "text": "..."}}` | What a task has written; or an `error` instead of the `text` |
| `{"error": "..."}` | It has printed something that is not valid. It is in Atlas's log too |

A manager should skip lines and keys that it does not know.

A node:

```json
{"node": {"id": "node-1", "status": "up", "os": "linux", "arch": "amd64", "cpu": 4.0, "memory": 8000000000,
          "free": {"cpu": 3.5, "memory": 7000000000}, "volumes": ["data"], "ports": ["8080", "53/udp"], "address": "10.0.0.1"}}
```

`status` is `up`, `down`, `lost`, `removed` (a person said that the machine is gone, with `atlas nodes remove`; it is up again if it comes back) or `unverified` (after a recovery its worker cannot show where its containers come from, and an admin has to decide: see [recovery](recovery.md#workers-that-cannot-show-where-they-come-from); its tasks are not lost); tasks can only be placed on a node that is up. `cpu` is in CPUs,
`memory` in bytes. `volumes` are those that it offers, `ports` those that are taken. `address` is where other
machines reach it, or empty if that is not known.

A task:

```json
{"task": {"id": "job-1", "owner": "batch", "group": "", "node": "node-1", "image": "busybox", "cpu": 0.5, "memory": 67108864, "ports": ["8080:80"],
          "state": "exited", "ended": true, "stopping": false, "exit_code": 0, "message": ""}}
```

`owner` is the manager it belongs to. `state` is one of [these](state.md#tasks), and `ended` says
whether it is one of the last. `stopping` is whether it has been asked to stop. There is an
`exit_code` if it has exited, and a `health` (`unknown`, `good` or `bad`) if it is checked.
`taken_over` is there, and true, if a recovery took it over from its worker. `doubtful` is there, and
true, if it was taken over with the proof of a master that was blocked later: see
[recovery](recovery.md#the-boundary).

## What it can say

| Line | |
|---|---|
| `{"claim": {"id": 1, "tasks": [...]}}` | Start these tasks |
| `{"stop": "job-1"}` | Stop one of its tasks |
| `{"seen": "job-1"}` | It knows how this task ended, so the cluster may forget it |
| `{"log": {"task": "job-1", "lines": 100}}` | What has this task written last? One at a time |
| `{"document": "..."}` | Keep this text, at most 512 KiB. The masters store it, so it survives any machine |

What it prints must not stay in a buffer. Atlas sees to that for Python; elsewhere, flush the output after each
line. Standard error is free to use, and ends up in the same log as Atlas's own.

### Claims

```json
{"claim": {"id": 1, "tasks": [{"id": "job-1", "node": "node-1", "image": "busybox", "args": ["echo", "hi"], "cpu": 0.5, "memory": "64m"}]}}
```

It must be on a single line. A task needs an `id`, a `node` and an `image`. It may have a `group`, and all that
a [service](services.md) may have: `cpu`, `memory`, `args`, `env`, `ports`, `mounts`,
`stop_timeout` and `health`. Memory may be a number of bytes too.

Several tasks in one claim start together, or not at all. With
`"unless": [{"node": "node-1", "group": "web"}]` the claim only counts if this manager has no task in
that group on that node.

The answer has the same `id`:

```json
{"claim": {"id": 1, "accepted": true}}
{"claim": {"id": 1, "accepted": false, "reason": "no_room", "message": "...", "task": "job-1"}}
```

| `reason` | |
|---|---|
| `no_room` | The node has too little CPU or memory left |
| `no_node` | There is no such node, or it is not up |
| `no_volume` | The node does not offer a volume that the task mounts |
| `port_taken` | A port is in use there |
| `exists` | There is a task with that ID already, or there was one not long ago. Every task needs a new ID |
| `condition` | What is in `unless` does not hold |
| `unseen` | Too many tasks have ended of which the manager has not said that it has seen it |
| `fenced` | Another instance of this manager has taken over |
| `recovering` | The cluster is being [recovered](recovery.md). Claim again once it is done: the master does not keep the claim |
| `invalid` | There is a mistake in the claim |

Accepted means that the place is taken. What becomes of the task comes as `task` lines.

## When something fails

**The connection.** The manager does not notice, except that it gets a new `start` and everything that follows.
What it prints meanwhile waits. A claim without an answer is sent again, and starts nothing twice.

**The manager.** When it ends, so does Atlas, with the same exit status. Its tasks keep running. When
it starts again it gets all its tasks, also the ones that ended meanwhile, as long as it has not
said that it has seen them. So it only needs to store what it wants to keep.

**Stopping.** When Atlas is stopped or upgraded, the manager's standard input ends, and on Linux it
gets a `SIGTERM`. It has five seconds.

**All masters.** After a [recovery](recovery.md#what-managers-are-told) the master knows only the
tasks whose containers are still there. A task that the manager started, and that is not in the list,
is *unknown* while its node is not up: its machine may still be running it. Once its node is up, it is
*absent*: its container is gone, and how it ended is not known. Only a manager that keeps what it
started can tell these apart; [examples/batch.py](../examples/batch.py) does.

**Two with one ID.** The newest takes over, and the other is stopped. With `--standby` it waits instead,
until the other is gone; its program is not started before that.

## Listing and removing managers

```
atlas managers                 # those that are connected, or have something in the cluster
atlas managers remove batch
```

A manager that is gone for good leaves its tasks running. Removing it stops them, and the masters
forget its document, its secret, and how its tasks ended. **This cannot be undone.** For the supervisor that means all
its services.

It has to be stopped first: a manager that runs would start everything again. If an instance of it is still running
somewhere, cut off from the cluster, it is refused when it returns. A new one may connect as if it
had never been there before. To prevent that too, [block its certificate](security.md#blocking-certificates):
`atlas cert block batch`.

## On a server

On your own computer:

```
atlas manager --create-config batch -- python batch.py
```

This makes a folder `batch`, with a certificate, the settings and a file for systemd. Put `batch.py` in it,
copy it to a server, and start it there:

```
atlas manager batch
```

The program is started in that folder. To have systemd start it, and again if it fails, see the top of
`atlas-batch.service` in there.
