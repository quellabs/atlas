# Architecture

```
   atlas (CLI)      supervisor        other managers
        \                |                /
         \  claims       |               /
          v              v              v
       +-----------------------------------+
       |  atlas master   (leader)          |      cluster state:
       |    ^  Raft  v                     |      nodes, tasks, epochs,
       |  atlas master   atlas master      |      documents
       +-----------------------------------+
            |  start, stop       ^  status
            v                    |
       atlas worker          atlas worker         one on every node
            |                    |
          Docker               Docker
```

## The parts

There is one program, `atlas`. Three of its commands keep running, and are the parts of a
cluster. They are packed together so that there is one thing to install, of one version;
but each is a process of its own, and they only talk over the network. So the supervisor for
services has no advantage over one that you write yourself.

`atlas dev` starts all three on one machine.

**atlas master** holds the state of the cluster, and is the only one that can
change it. It decides whether a claim is accepted. It does *not* decide what
should run or where: it knows nothing about services. Several masters keep the
same state; one of them, the leader, does the talking. The masters also serve a
[web page](web.md) to admins: the cluster as it is, of every manager alike. Services
are on it from what the supervisor stores and publishes, as any manager may
([status](managers.md#status)); an admin changes them there by storing its document,
as `atlas deploy` does.

**atlas worker** runs on every node. It starts and stops containers as it is told
to, and reports what became of them.

**Managers** decide what runs where; Mesos calls them frameworks. `atlas supervisor` is one: it gets a
description of services and keeps them running. You can [write one](managers.md) in any language, without
changing the master.

**`atlas execute`** is not a manager: it is a person who runs one task, as an admin. It picks the node
itself, the one with the most free memory that offers the volumes it mounts, and the master checks that claim as it checks any. Such
tasks belong to `cli`, a name that no manager can have.

## Small kernel, independent managers

Mesos, which inspired Atlas, has the master *offer* resources to managers, one
at a time. A manager sees only what it is offered, and holds up the others
while it thinks.

Atlas does what Google's Omega did instead. Every manager sees the whole state
of the cluster, decides for itself, and submits a **claim**: "task X on node 3".
The master checks the claim against the state as it is *now*. If someone else got
there first the claim is rejected, and the manager, which has seen the change
by then, tries again.

- Managers do not wait for each other.
- The rules that protect the cluster (no overcommitted nodes, no port used twice, no task
  on a node without its volumes)
  are in one place, whatever mistakes a manager makes.
- The cost is that some claims are rejected. That is cheap, and rare as long as
  nodes have room.

What a node has is part of that shared state: its resources, its platform, the names of the
[volumes](worker.md#volumes) it offers, and its [attributes](worker.md#attributes). A claim always
names a node, but how a manager picks one is its own business. `atlas supervisor` goes by what a
service needs, and by the [constraints](services.md#constraints) that a service may have;
`atlas execute` only by what the task needs. The masters do not know about either: they check the
claim, whatever node it names, and never against the attributes.

## Rules that the rest follows from

1. **The state changes in one place.** Every change is a record. It is stored
   first and applied afterwards, and applying it is deterministic: the same
   records in the same order give the same state. That is how a master rebuilds
   its state when it starts, and how several masters stay identical.
   See [state.md](state.md).

2. **Nothing is forgotten by disconnecting.** Every program reconnects by itself
   and then reports its whole situation: a worker all of its containers, a master
   the whole state. There are no messages that must not be lost, so there is no
   bookkeeping of which ones were.

3. **Containers outlive everything.** Stopping or crashing a worker, a master or
   a manager stops no containers. They carry labels, by which a restarted worker
   recognizes them.

4. **One holder per name.** Everyone who connects has an ID. If two try to use the
   same one, the newest wins and the other is told to stop. See
   [fencing](state.md#fencing).

5. **When in doubt, leave it running.** A worker that loses the master keeps its
   tasks going. A container nobody knows is left alone, not killed.

6. **One thread.** Each part runs on one event loop (libuv), so there are no
   locks. Only writing to disk happens on another thread.

## Dependencies

C11, and four libraries, all built from source at a fixed version:

| Library | For |
|---|---|
| libuv | Event loop, network, files |
| mbedTLS | TLS and certificates |
| llhttp | HTTP: Docker's responses, the managers' API, and the web page |
| yyjson | JSON, for Docker and the services file |

Linux is the main platform; Windows works too.

## How large a cluster can be

`tools/cluster-load.py` measures it: real masters, with TLS and a journal on disk, and simulated workers
that have no containers. It needs no Docker:

```
python tools/cluster-load.py build --workers 1000 --tasks 10
```

It lets all workers connect at once, starts the tasks, replaces 20 of them a second, and then kills the
leading master. It fails if a node or task is lost, or a task is started twice. On one computer with
Linux (in WSL) and an AMD Ryzen 5 3600, which ran three masters and all the workers:

| | 1,000 workers, 10,000 tasks | 3,000 workers, 30,000 tasks |
|---|---|---|
| All workers connected | 5 s | 17 s |
| All tasks running | 9 s | 41 s |
| Leader while nothing happens | under 1% of a CPU, 58 MB | 2% of a CPU, 170 MB |
| Leader while 20 tasks a second are replaced | 8% of a CPU | 13% of a CPU |
| All workers back after the leader was killed | 8 s | 23 s |

Larger clusters have not been tried. Nor does this show a real network, slow disks or containers.

A master keeps a connection to each worker, and each takes an open file. When it starts, it raises its
own limit on open files as far as the system allows (`ulimit -Hn`), so usually there is nothing to set. If it runs
out after all, nobody else can connect, and its log says so. Then raise that limit: with systemd,
`LimitNOFILE=` in the master's service file.

## When the network or a disk fails

Two tests let a running cluster of three masters meet these. Both run on one computer, and every night
in CI:

```
python tools/test-network.py build
python tools/test-disk.py build
```

`test-network.py` cuts the network with proxies between the programs, with real workers and containers,
so it needs Docker. It cuts off the leader from everyone, all masters from each other, and a worker from
all masters, and mends it again. `test-disk.py` fills the disk of the leading master and then of one
that follows, with simulated workers. On Linux it makes a small disk itself; on Windows it takes a folder
on one, with `--disk`.

They do not show a network that is slow or loses packets, one that works in one direction only, or a
full disk of a worker.

## Where things are

| Directory | Contents |
|---|---|
| `include/atlas` | Messages, sessions, and what else the parts share |
| `examples` | A [manager](managers.md) to start from |
| `src/net` | Frames, connections, TLS, sessions, message encoding |
| `src/core` | The cluster state and its rules; shared helpers |
| `src/raft` | Raft itself, without any input or output |
| `src/master`, `src/worker`, `src/services`, `src/cli` | The parts, and the commands |
| `src/manager` | The JSON of the [managers' API](managers.md), and the client of it that the supervisor uses |
| `src/web` | HTTP, for the managers' API and the [web page](web.md) that the masters serve to admins |
| `tests` | Unit tests; `tools/e2e.sh` tests everything with real containers, and [others](#when-the-network-or-a-disk-fails) what happens when the network or a disk fails |
