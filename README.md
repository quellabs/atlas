# Atlas

Atlas runs Docker containers on a group of servers, as if they were one computer. You say what
should run; Atlas picks a server with room, starts it there, and keeps it running when containers or
servers fail.

Its design comes from [Mesos and Omega](#where-the-ideas-come-from). As in Mesos, the master only
guards the cluster's resources, and separate programs, *managers*, decide what runs. As in Omega,
every manager sees the whole cluster and claims what it needs; the master checks each claim, and the
first valid one wins.

It is one program, written in C. Nothing runs next to it: no database, no etcd or ZooKeeper, and no
agent other than its own. Containers keep running when any part of Atlas stops.

```
atlas master                      # keeps the state of the cluster
atlas worker                      # one on every server: runs the containers
atlas supervisor                  # keeps your services running
atlas deploy services.json        # what should run
```

## Who it is for

- **Teams running their own servers** that want their applications to survive a failed container or server,
  and to be updated without logging in to each machine, without the weight of Kubernetes and the
  people it takes to run it.
- **People who write their own scheduler.** What runs on the cluster is decided by *managers*:
  programs that talk to Atlas through a documented HTTP API, in any language. The one for services
  comes with Atlas, and has no rights that yours lacks.

## What it does

**Services.** A file says which images should run, how many copies, with how much CPU and memory, and
with which ports, volumes, environment and health check:

```json
{ "services": { "web": { "image": "nginx:1.29", "count": 2, "memory": "256m", "ports": ["8080:80"] } } }
```

`atlas deploy` hands it to the cluster. A copy that fails is started again, on another server if its
own is gone. An update replaces one copy at a time, and stops as soon as a new copy is not healthy. A
copy gets the time it needs to stop, so a long job is not killed halfway. Services can also be changed
on the masters' [web page](docs/web.md).

**One-off tasks.** `atlas execute` runs one container, such as a database migration, waits for it,
and exits with its exit code. It can mount the same volumes as the services.

**Your own managers.** Batch jobs, CI runners or anything else that is not a service: a manager
subscribes to the cluster, sees all servers and what they have left, and claims a place for each
task. The master checks every claim, so no server is overfilled and no port is used twice, whatever
a manager gets wrong. A complete one is [examples/batch.py](examples/batch.py).

**Finding each other.** Containers use the network of their server: a service's port is a port of the
machine it runs on, a resource like CPU and memory, which the master gives to one task only. A program
[asks the masters](docs/lookup.md) where another service runs, and gets the addresses and ports of
its healthy copies.

**Keeping running.** Three masters agree through Raft, so one may fail. Each part needs only one
master's address to start. The masters keep their list in their journal. Workers, the `atlas` command,
the supervisor and other managers ask a master for it, keep it, and find the leader through it, also
while the master they were given is down or has been removed. A spare supervisor takes over from the first. If
most masters are lost for good, the cluster can be [recovered](docs/recovery.md) from the workers,
which know what runs.

**Security.** Every connection is mutual TLS, with certificates from the cluster's own CA. A lost
certificate can be blocked. See [security.md](docs/security.md).

**Upgrading Atlas itself.** `atlas upgrade ./atlas-new` replaces the program on every server, one at a
time, while the containers keep running. If the new program does not work on a server, the old one is
put back there, and the upgrade stops.

## What it does not do

Atlas is run by people who trust each other. It has no quotas, priorities or fair division between
teams, and one kind of admin, who may do everything.

An update has a short gap per copy, as the new one starts after the old one has ended, and secrets in
environment variables can be read by every admin. [The guide](docs/guide.md#what-it-does-not-do-yet)
has the full list.

Atlas is in development, before 1.0. Until then, commands, file formats and the manager API may still
change.

## Trying it

Needed: Docker, and to build it a C11 compiler, CMake 3.20 or later, Ninja and Git.

```
cmake -B build -G Ninja
cmake --build build
```

The result is `build/atlas`; copy it to a directory on your `PATH`. Then:

```
atlas dev                        # a master, a worker and a supervisor on this machine
```

In another terminal, with the `services.json` from above:

```
atlas execute --image=ubuntu:latest --command="echo hello"
atlas deploy services.json
atlas status
```

A cluster of several servers is set up from your own computer, which keeps the cluster's CA:

```
atlas init prod                              # the CA of the cluster prod
atlas cluster prod --master 10.0.0.1:7400    # where its first master will be
atlas admin --create alice                   # your identity in it
atlas master --create-config m1 --new-cluster
atlas worker --create-config node-1
atlas supervisor --create-config services
```

Each `--create-config` makes a folder to copy to its server, where `atlas master m1`,
`atlas worker node-1` or `atlas supervisor services` starts it. A part's settings are in its folder's
`config.json`, which lists them all. Another admin gets an identity from `atlas admin --create bob`, and
takes it on their own computer with `atlas admin --use bob-prod`.

[The guide](docs/guide.md) goes on from there: services, the web page and daily operation, and
[setup.md](docs/setup.md) has all of setting up.

## Where the ideas come from

Atlas is built on three papers on cluster management. It copies none of them, but takes what Atlas
needs.

### Mesos: the shape

Mesos treats the machines of a data centre as one pool of CPU and memory. Its master only looks after
that pool. *What* runs is decided by separate programs, which Mesos calls frameworks.

Atlas has the same split. The master keeps the state of the cluster and checks every claim against it,
but has no scheduler. **Managers** decide what runs and where: `atlas supervisor` for services, and
any program of your own for other work. Every manager is equal, uses the same documented protocol,
and may run anywhere. A worker on every machine runs the containers, and decides nothing.

### Omega: how decisions are made

Here Atlas leaves Mesos. In Mesos the master *offers* resources to one framework at a time; that
framework sees only what it was offered, and while it decides, nobody else can have it.

Omega turned this around, and so does Atlas. Every manager sees the **whole cluster**, decides for
itself, and hands in a claim: "this task on that machine". The first valid claim wins; a manager that
was too late looks again and retries. Conflicts are allowed because they are rare and cheap. Unlike
Omega, where schedulers wrote to a shared store, the Atlas master checks each claim, so its rules hold
whatever a manager does wrong: no machine overfull, no port used twice, no task without its volumes.

### Borg: keeping it running

From Borg come the things that make a cluster dependable:

- **Say what you want, not what to do.** A service is a description with a number of copies, and a
  failed copy is replaced. Borg does this in its master; Atlas leaves it to a manager, the supervisor,
  so that other kinds of work are not forced into the same mould.
- **Running tasks do not depend on the master.** In Borg, as in Atlas, containers go on when the
  masters or a machine's agent are gone, and are taken over when they return.
- **A small group of masters that agree.** Borg replicates its master with Paxos; Atlas uses Raft, built
  in, where Mesos needs ZooKeeper.

### Left out on purpose

These systems were made for clusters shared by many teams that do not trust each other. Atlas has no quotas,
priorities, preemption or fair division between managers, and nothing like Kubernetes' Pods or
Operators. It adds an idea only when it needs one.

### The papers

- *Mesos: A Platform for Fine-Grained Resource Sharing in the Data Center*, Hindman et al., NSDI 2011.
- *Omega: flexible, scalable schedulers for large compute clusters*, Schwarzkopf et al., EuroSys 2013.
- *Large-scale cluster management at Google with Borg*, Verma et al., EuroSys 2015.
- *In Search of an Understandable Consensus Algorithm* (Raft), Ongaro and Ousterhout, USENIX ATC 2014.

## More

[docs/](docs/README.md) explains how Atlas works inside, and why it was built that way.

## License

Atlas is free software under the [Apache License, Version 2.0](LICENSE): you may use, change and
pass it on, also commercially. The libraries in the program have licenses of their own:
see [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).
