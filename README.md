# Atlas

Atlas makes a group of machines look like one large computer, on which independent applications run
in Docker containers. You say what should run; Atlas finds a machine with room, starts it there, and
keeps it running. Work that is not a service, such as batch jobs, is decided by programs of your own,
in any language.

It is one program, written in C, with no database or coordination service next to it. Containers keep
running when any part of Atlas fails.

```
atlas master --new-cluster        # keeps the state of the cluster
atlas worker                      # one on every machine: runs the containers
atlas manager supervisor          # keeps your services running
atlas deploy services.json
```

## Where the ideas come from

Atlas is built on three papers on cluster management. It copies none of them, but takes what fits a
small cluster.

### Mesos: the shape

Mesos treats the machines of a data centre as one pool of CPU and memory. Its master only looks after
that pool. *What* runs is decided by separate programs, which Mesos calls frameworks.

Atlas has the same split. The master keeps the state of the cluster and checks every claim against it,
but has no scheduler. **Managers** decide what runs and where: `atlas manager supervisor` for
services, and any program of your own for other work. Every manager is equal, uses the same documented
protocol, and may run anywhere. A worker on every machine runs the containers, and decides nothing.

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

These systems were made for many thousands of machines shared by many teams. Atlas has no quotas,
priorities, preemption or fair division between managers, and nothing like Kubernetes' Pods or
Operators. It adds an idea only when it needs one.

### The papers

- *Mesos: A Platform for Fine-Grained Resource Sharing in the Data Center*, Hindman et al., NSDI 2011.
- *Omega: flexible, scalable schedulers for large compute clusters*, Schwarzkopf et al., EuroSys 2013.
- *Large-scale cluster management at Google with Borg*, Verma et al., EuroSys 2015.
- *In Search of an Understandable Consensus Algorithm* (Raft), Ongaro and Ousterhout, USENIX ATC 2014.

## Building

Needed: a C11 compiler, CMake 3.20 or later, Ninja and Git.

```
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build
```

The result is `build/atlas`. `atlas dev` runs a whole cluster on one machine, to try it.

## More

[docs/](docs/README.md) explains how to use Atlas, how it works inside, and why it was built that way.

## License

Atlas is free software under the [Apache License, Version 2.0](LICENSE): you may use, change and
pass it on, also commercially. The libraries in the program have licenses of their own:
see [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).
