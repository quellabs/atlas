# Upgrading

```
atlas upgrade ./atlas-new
```

This gives every server in the cluster a new Atlas, one at a time, while containers keep running.

## What happens

1. Your computer signs the program with the key in the `ca` folder, and sends it to the leading
   master.
2. The leader orders one server to upgrade. That fetches the program, checks the signature, and
   stops; the new program takes its place.
3. Once that server is back and at work, the next one follows: first the other masters, then the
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
or supervisor must connect. If it does not, or ends before that, **the old program is put back**.
Nothing has to be reachable for that. The upgrade stops there, so at most one server has tried it.

The upgrade also stops if a master or worker does not come back within three minutes. It goes on
without a supervisor that does not: that may be someone's own program, which knows nothing of
upgrades, and must not keep the cluster from them.

To go on, or to go back to the old version, run `atlas upgrade` again with the program that all
servers are to have.

Who puts it back? A program that does not work cannot. So the process that was running before the
upgrade stays, as the *keeper*: it starts the new program as a child, and is told by it over a pipe
that it works. It also stays for later upgrades, so after one there are two `atlas` processes for
each part.

## A server that is away

It is upgraded when it connects again, even days later, if the leader still has the program. The
leader's own program counts, so for servers of the same kind this always works.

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

Atlas has to be allowed to write in that directory. Several parts on one machine can share it.

## Versions that understand each other

During an upgrade, old and new have to work together. `include/atlas/msg.h` has two numbers:

- `AT_PROTOCOL_VERSION`: the language that this program speaks. It goes up with any change to what
  is sent or saved.
- `AT_PROTOCOL_OLDEST`: the oldest that it still understands.

HELLO says which language a client speaks. If the master does not know it, the client tries its
older ones. A master uses with each peer only what that one understands.

What the masters save goes to all of them, so there it is the oldest that counts. That is the
cluster's **level**. While masters are being upgraded it stays as it is. Once each of them is
connected and knows a newer one, the leader commits a record, `R_LEVEL`, that raises it. From then
on:

- a record of the newer kind may be saved;
- an older master is refused, as it would not understand those. A program that does not know the
  level cannot be sent with `atlas upgrade` any more.

So going back is possible between versions that speak the same language, or as long as the level has
not been raised.

### When changing what is sent or saved

1. Raise `AT_PROTOCOL_VERSION`, and keep `AT_PROTOCOL_OLDEST` one behind it.
2. Send new messages and fields only to a peer whose `at_peer_version` is new enough.
3. Save new records only if `cluster->level` is.
4. Run `tools/test-upgrade.sh` with the previous version and the new one.

## Choices

**Signing on the person's computer.** It would be simpler to let the masters check that it is an
admin who sends the program. But then whoever breaks into one master has all servers at once. The
`ca` folder is already what must be kept safe.

**The program is not in Raft.** The state that the masters share would grow by megabytes, and is
sent around as a whole now and then. The leader's own program serves as the copy instead: a master
that has been upgraded can pass on what it runs.

**The leader goes last.** Every change of leader interrupts claims for a second or two, and this way
there is only one.

## Language 7

It lets supervisors change their document and read logs, for the [web page](web.md). Upgrade the
masters first, as `atlas upgrade` does by itself: with older masters a supervisor shows the page, but
nothing can be changed on it, and no password reaches it.

## Language 8

It adds [logins for registries](security.md#logins-for-registries). The masters accept one only once
all of them speak it. Workers that do not yet speak it run everything but private images.

## Language 9

A claim that is rejected because of a port says so; older programs are told that there was no room.
Whoever watches the cluster also sees which ports of each node are taken (`atlas nodes` shows them),
so that it need not find out by claiming them.
When a supervisor stops a task its epoch is saved too, once all masters speak this language. From
then on they also keep how its tasks ended until it [has seen that](state.md#tasks), unless it is too
old to say so.

The password of the web page is now a secret of the supervisor whose page it is. **After upgrading,
set it again**, with `atlas password`: until then the page lets nobody in. The old one is not taken
over, as every supervisor has seen it.

## What it does not do yet

- **Each kind of machine needs its own program.** With both Linux and Windows servers, run the
  command once for each. If the leader changes in between, a master can only pass on the program for
  its own kind, and the other may have to be sent again.
- **A server with a version from before 0.6** has to be upgraded by hand, once: replace the program
  and restart. Such versions work together with 0.6, so this can be done one server at a time,
  without stopping any service.
- **All servers get the same version.** A program that was replaced by hand on one of them is
  replaced by the cluster's.
