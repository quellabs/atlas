# Upgrading

```
atlas upgrade ./atlas-new
```

This gives every part of Atlas in the cluster a new program, one at a time, while containers keep
running.

## Who is upgraded

Atlas upgrades the processes that run its own program:

| Part | Upgraded by |
|---|---|
| Masters | Atlas |
| Workers | Atlas |
| Supervisors | Atlas |
| A [manager of your own](managers.md) | Whoever runs it |

**A manager of your own is not part of an upgrade.** Atlas does not install or restart it, and does
not wait for it. Its operator upgrades it when they choose. It keeps working throughout, with old and
new masters alike: Atlas keeps the [manager API](managers.md) compatible across an upgrade. This is
how Mesos did it too: the cluster's operator upgraded the masters and agents, and each framework's
operator its scheduler.

The supervisor is Atlas's own, so Atlas replaces and restarts it. That is a matter of looking after
its own processes, not of deciding what runs: it uses the manager API as any other manager does,
before and after, and an upgrade gives it nothing that another manager lacks. Every process of one is upgraded, also one that stands by while another instance of it is
connected: being upgraded does not depend on deciding what runs.

Several processes can have the same manager's certificate. To tell them apart, each picks a random
number when it starts, and keeps it when it is upgraded. That number is not a manager: it has no
epoch, is not fenced, is not stored by the masters, and changes nothing about what the manager may
do. Only the leading master knows it, in its memory.

To be upgraded, each process of a supervisor registers with the leading master as
soon as it starts, with its certificate and its number. It does so on a path of the master's API of
its own, `/api/v1/upgrade`, which is not part of the [manager API](managers.md) and gives no rights
over tasks. The registration is separate from the subscription, so a process that stands by
registers too. It finds the leader as the subscription does, through the masters that the process
keeps in `cluster.json` ([managers](managers.md#finding-the-leader)), so it registers also while the
master it was given is down. The leader orders the process to upgrade there, and the process fetches
the program there too. Without TLS nothing is signed, so nothing is upgraded and nothing registers.

## What happens

1. Your computer signs the program with the key of the CA of the current cluster, and sends it to the leading
   master.
2. The leader orders one part to upgrade. That fetches the program, checks the signature, and
   stops; the new program takes its place.
3. Once that part is back and at work, the next one follows: first the other masters, then the
   workers, then the supervisors, and the leader last.

Meanwhile the cluster works as always: services can be deployed, claims are decided and failed
containers are replaced. When the leader itself goes, another master takes over, as after a crash.

`atlas upgrade` follows all this, but is not needed for it: press Ctrl+C and the upgrade goes on.
There is one exception. If the leading master is lost before it has upgraded any other master, the
next one knows nothing of the upgrade, and the command has to be given again.

Without a program, the command shows what every server has:

```
atlas upgrade
```

## If the new program does not work

A new program has a minute to show that it works: a master must lead or find the leader, a worker
must connect, and a supervisor must subscribe, or be told that another instance of
it is connected and that it stands by. If it does not, or
ends before that, **the old program is put back**. Nothing has to be reachable for that. The upgrade
stops there, so at most one part has tried it.

The upgrade also stops if a part that was ordered to upgrade does not come back within three
minutes.

To go on, or to go back to the old version, run `atlas upgrade` again with the program that all
servers are to have.

Who puts it back? A program that does not work cannot. So the process that was running before the
upgrade stays, as the *keeper*: it starts the new program as a child, and is told by it over a pipe
that it works. It also stays for later upgrades, so after one there are two `atlas` processes for
each part.

## A part that is away

It is upgraded when it connects again, even days later, if the leader still has the program. The
leader's own program counts, so for parts on the same kind of machine this always works. This
holds for a supervisor too.

Atlas keeps a record of every master and worker, so it knows one that is away. Of the processes of
supervisors it keeps none, and so it only knows those that it sees:

- **An upgrade counts every process that was connected while it went on.** One that was connected
  and then went away stays in the list, as away and not upgraded, until the next upgrade begins. If
  it comes back as the same process, its keeper having started it again, it is upgraded then. If
  it comes back as a new one, such as after its machine restarted, that is upgraded as any process
  that registers, and the old one stays in the list.
- **One that was not connected at all meanwhile**, such as a spare that was switched off, is not
  known to the upgrade, and still has the old program. Once it connects, it is upgraded at once.
  Until then it works as any manager does with newer masters. `atlas upgrade` shows the processes
  that it knows, so look there for one that is missing.

A process that was away for two changes of the protocol cannot be upgraded by itself, as with a
server: put the current program on it by hand.

## Who may upgrade

Only someone who has the CA's key, *not* every admin: the new program gets full control of each
server. Every server checks the signature for itself. So neither a stolen admin certificate nor a
master that was broken into can install anything.

The signature also covers when it was made, and a server refuses what is older than it has. So an
old program with a known weakness cannot be sent again by someone who kept a copy. This does not
protect a server whose program was replaced by hand, as that has no date.

A cluster without certificates, such as that of `atlas dev`, cannot be upgraded this way.

## Files

Next to the program, here `/usr/local/bin/atlas`, there can be:

| File | |
|---|---|
| `atlas.new` | The new program, while it is being fetched |
| `atlas.old` | The one from before. On Windows, `atlas.old2` and so on if it was still in use |
| `atlas.upgrade` | What was signed: which program, when, and the signature |
| `atlas.upgrade.old` | The same of the program before |
| `atlas.refused` | The same of a program that did not work here |
| `atlas.linux-amd64` | On a master: a program that was sent to it |

Atlas has to be allowed to write in that directory. Several parts of one cluster on one machine can
share it. Parts of different clusters must run different program files, or the upgrade of one
cluster replaces the other's program: see [setup.md](setup.md#a-second-cluster-on-the-same-machines).

## Versions

During an upgrade, old and new have to work together, and it must be possible to go back. Two
things can differ between Atlas's programs. Each has a number of its own in `include/atlas/msg.h`,
and next to it the oldest one that the program still understands.

**The protocol**, `AT_PROTOCOL_VERSION`: what is sent. The two sides of each connection choose one
for themselves. A client says in `HELLO` which one it speaks; if the master does not know it, the
client tries an older one. So a new master can have old and new workers at the same time.

**The state**, `AT_STATE_VERSION`: what the masters save. They have one for all of them, as they all
read and write the same records. A new program *reads* the older version too, but that does not mean
that it *writes* the newer one. The leader only lets them all do so, with a record `R_VERSION`, when

- every master is connected, and knows it;
- no upgrade is going on, or has stopped halfway; and
- that has been so for ten minutes.

Until then they save everything as before, so the old program can be put back on any of them. After
that it cannot: `atlas upgrade` refuses it.

Only the leader keeps that time. The others go by the record, which counts once most masters have
it, like any other. If the leader is lost before that, the next one either has the record, and
finishes it, or it starts counting the ten minutes anew.

`atlas upgrade` refuses every program that cannot talk with the servers as they are now, or cannot
read what is saved. A master that is started with such a program anyway stops before it has written
anything, and other masters refuse one that cannot read what they save.

**A server that was away for two changes of the protocol cannot connect any more**, and so cannot be
upgraded by itself: a program understands one version back. Its containers keep running. Put the
current program on it by hand and start it; then it is like any other again. With the state this
cannot happen: the masters do not change its version while one of them is away.

**The manager API** is a third thing, and not one of Atlas's programs talking to another: a manager of
your own is not upgraded with the cluster. So it has to keep working when the masters change under
it, also while some are old and some new. Atlas keeps the manager API compatible for that: see
[its versions](managers.md#versions-of-the-api).

### When changing something

Until the first release that someone runs, leave these numbers at 1: there is no older program to
talk to, or saved state to read. The steps below start with the first change after that release.

1. If something that is sent changes, or what it means, raise `AT_PROTOCOL_VERSION`. If it is saved
   too, or if the same record now leads to something else, raise `AT_STATE_VERSION`: masters that do
   not do exactly the same with a record end up with different states.
2. Keep the oldest one behind, and the old way working for it: look at `at_peer_version` or
   `at_client_version` before sending, and at the cluster's `version` before saving. Many messages
   are saved as they came, such as a claim. Such a message has to be saved in the form that the
   cluster's `version` has, whoever sent it.
3. If the old and the new cannot work side by side, raise the oldest one as well. Then
   `atlas upgrade` refuses the program, instead of breaking the cluster halfway. The same goes for
   `FILE_VERSION` in `src/master/state/journal.c`.
4. Remove the old way after the next change. This is the only place where Atlas keeps one.
5. Run `tools/test-upgrade.sh` with the previous version and the new one.

## Choices

**Signing on the person's computer.** It would be simpler to let the masters check that it is an
admin who sends the program. But then whoever breaks into one master has all servers at once. The
folder of the CA is already what must be kept safe.

**The program is not in Raft.** The state that the masters share would grow by megabytes, and is
sent around as a whole now and then. The leader's own program serves as the copy instead: a master
that has been upgraded can pass on what it runs.

**The leader goes last.** Every change of leader interrupts claims for a second or two, and this way
there is only one.

**Managers of your own are upgraded by their operators.** Atlas cannot know what a new version of a
program that it did not write is, nor how to start it. Taking part in upgrades would also be one
more thing that every manager has to get right. So Atlas only keeps its side compatible, as Mesos
did for frameworks.

## What it does not do yet

- **Each kind of machine needs its own program.** With both Linux and Windows servers, run the
  command once for each. If the leader changes in between, a master can only pass on the program for
  its own kind, and the other may have to be sent again.
- **All servers get the same version.** A program that was replaced by hand on one of them is
  replaced by the cluster's.
