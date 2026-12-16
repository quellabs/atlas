# Several masters: Raft

One master is a weak spot: while it is away nothing can be started or replaced (though
everything keeps running). With several, one of them takes over within seconds.

| Masters | May fail |
|---|---|
| 1 | 0 |
| 3 | 1 |
| 5 | 2 |

Two is worse than one: both are needed. Three is right for nearly everyone.

## What it does

The masters agree on one list of records, the **log**, and each applies it to its own copy of
the state. Since [applying is deterministic](state.md), the copies are the same.

They choose a **leader**. Only the leader adds to the log, and only it talks to workers,
managers and people; the others refer them to it. A record is **committed** when most
masters have it on disk. From then on it cannot get lost, since any new leader must be chosen
by most masters, and so by at least one that has the record. Masters do not vote for one whose
log is behind their own.

Time is divided into **terms**, numbered upward, with at most one leader each. Whoever sees a
higher term than its own knows it is out of date.

This is the algorithm of Ongaro and Ousterhout, *In Search of an Understandable Consensus
Algorithm*, and section numbers below refer to Ongaro's thesis, *Consensus: Bridging Theory and
Practice*.

## How it is built

| Part | Job |
|---|---|
| `src/raft/raft.c`, `log.c` | The algorithm. No input or output, no clock and no randomness of its own |
| `src/master/state/replica.c` | Connects it to the journal, the network and the cluster state |
| `src/master/state/journal.c` | The file |

The algorithm is told "time has passed", "this message arrived", "this is on disk now", and calls
back to send, store and apply. So a test can be its network, its disks and its clock:
`tests/test_raft.c` runs whole clusters in one process, with messages lost, delayed, repeated and
reordered, masters crashing and forgetting what was not on disk, and masters joining and leaving.
It does this thousands of times, from a number that reproduces each run exactly.

## Choices

**Asking before standing (9.6, "pre-vote").** A master that hears no leader for 1.5 to 3 seconds
first asks whether the others would vote for it. Only then does it start a new term. So a master
that was cut off for a while does not disrupt the others when it returns.

**A leader that reaches too few others steps down (6.2, "check quorum").** Otherwise a leader that
was cut off would go on thinking it was one, showing people a state that is out of date. And a
master that has recently heard from a leader votes for nobody else.

**A new leader first commits an empty record (6.4).** Until that is done it does not know which
records were committed, and it sends everyone away.

**One message with records at a time.** The leader waits for the answer to one before it sends the
next, to each of the others. Records that come in meanwhile go together in the next one. That makes
it simple, and is fast enough for this: the busiest clusters make some hundreds of changes a
second.

**Nothing is said before it is on disk.** A vote, or "I have that record", is held back until what it
depends on has been written. The leader sends records out while writing them itself, and counts
itself only once that is done.

**Snapshots.** A master that is so far behind that the leader no longer has the records it misses is
sent the whole state, in pieces. So is a new master, always. If it read the log from the beginning it
would come across old lists of masters. A master that has lost its journal, and takes part again,
would find itself in one of those, with a vote, and act on it. Each master compacts its
journal when it likes, as described in [state.md](state.md#on-disk).

## Adding and removing masters

The list of masters is in the log itself, as a record. It takes effect as soon as a master *has* it,
before it is committed (4.1). A master that is being removed may therefore still be needed to elect the
leader that completes its removal (4.2.2). One master at a time is added or removed: then any majority of the old
list and any majority of the new one have a master in common, so there can never be two leaders. The
next change has to wait until the last one is committed, and for the new leader's empty record (see
Ongaro's [correction](https://groups.google.com/g/raft-dev/c/t4xj6dJTP6E)).

**A new master does not vote at first.** It only receives, until it has caught up; then the leader
gives it a vote by itself. As it does not know the others yet, it answers over the connection that
the leader made. So a typing error in its address does no harm: a master that never shows
up never counts. Without this, adding a second master under a wrong address would stop the cluster
for good, as two masters need both.

**Removing is refused** if those that remain could not go on without the one being removed.

**A cluster has a number**, chosen at random when it is created. It is in every message between
masters, so two clusters cannot get mixed up, even if they have the same name.

**A master that lost its journal does not take part with its vote.** It may have promised to keep
records, or voted, and no longer know it. When a leader greets it as a master with a vote while it
knows nothing, it refuses and says so. It asks to join, as a new master does; the leader then takes
its vote away, in one change, and forgets what it had told the leader that it had. It gets its vote
back once it has caught up again, as a new master. Removing it and adding it again would be two
changes: a leader lost in between would leave the next one with a master of this cluster that is
not a member, which it refuses.

**A master that cannot read what the others save is refused.** See [upgrade.md](upgrade.md#versions).

## What others notice

Workers, managers and the `atlas` command may be given any master, or several. One that is not the
leader tells them who is. When a leader is lost, they are all disconnected; they look for the new
one, and report or ask for everything again, as after any disconnect.

Meanwhile containers keep running. The new leader considers every node disconnected until its worker
returns, and waits the usual minute before declaring it lost.

A claim that was under way may or may not have been committed. The manager finds out from the new
state, or sends it again.

## Operating

The first master starts a cluster. On your own computer, after `atlas connect 10.0.0.1:7400 prod`:

```
atlas master --create-config m1 --new-cluster
```

and on 10.0.0.1, in the directory to which the folder `m1` was copied:

```
atlas master m1
```

The address is where the others and the workers can reach it. Every other master starts without
`--new-cluster`, and asks the masters in its folder to let it join, as
[setup.md](setup.md#masters) describes:

```
atlas master --create-config m2
atlas masters
```

`--new-cluster` counts only while there is no journal, and only for a master that never belonged to a
cluster: one with a folder keeps that in its `cluster.json`. A master that has neither a journal nor
`--new-cluster` asks to join: creating a new, empty cluster by accident is worse. Until it is taken
in it takes no part in anything, so it does no harm if it should have had a journal.

A master that is gone for good is removed with `atlas remove master m2`. If it comes back, its
`cluster.json` says that it belonged to this cluster, and it is refused; to let it join again,
delete its journal and its `cluster.json`.
Services that have it as the bootstrap address for [lookups](lookup.md#the-masters) should be given
another one first, and deployed: new copies of them would reach no master.

A master is removed in one change of the list, which the masters that remain commit; the one removed
takes no part in that, and is not waited for. Raft sends entries only to the masters in the list, so a
follower that is removed never gets the list without itself. The leader tells it instead:

- Once the change is committed, the leader refuses the session that the master has with it, with the
  reason *removed* (see [network.md](network.md)).
- A master says in its `HELLO` which cluster it belongs to. When one of this cluster that is not in the
  committed list connects to the leader, also after it was away or restarted, it is refused the same
  way. Only the leader decides that: another master may not have the newest list yet.

A leader that is removed learns it from the list itself, and steps down. A master that knows that it
was removed takes no part any more, and its [API](managers.md) answers `410 removed`. That differs
from a member that knows no leader for the moment, during an election: that one answers `503
no_leader`, and will know a leader again. A removed master learns it only from a leader that it
connects to, which is one in the list that it last had: if all of those have been replaced since, it
does not learn it.

A first master that has lost its journal does not start a cluster of its own: its `cluster.json` says
that it belonged to one, so it asks to take part again. A master without a folder keeps no
`cluster.json`: give it `--new-cluster` only the first time.

**If most masters are lost for good**, the cluster cannot make changes any more. `atlas recover`
makes a new master lead what is left: see [recovery.md](recovery.md). The containers go on.
