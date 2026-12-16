# Setting up a cluster

A cluster grows one part at a time. Each part has its own folder, with its own identity and settings,
and finds the cluster by itself. There is no list of all machines anywhere: the masters know which
machines, masters and managers there are.

## Identities

| What | Made with | Where it stays |
|---|---|---|
| The CA of the cluster | `atlas init prod alice` | The folder `ca-prod`, on the admin's own computer. Never copied to a server |
| An admin | The same command | The folder `alice-prod`, on that admin's computer |
| A part | `atlas master --create-config m1`, and so on | A folder that is copied to the server where it runs |

The CA signs every identity. Its key is needed to make identities, to [recover](recovery.md), and to
[upgrade](upgrade.md), and for nothing else: no part needs it to connect.

`atlas init prod alice` makes what is missing, and never replaces anything. The first time, that is the
CA of the cluster `prod` and the identity of the admin `alice`. Later, on the computer that has the CA,
`atlas init prod bob` makes only an identity for another admin, to give to them. `atlas init` remembers
where both are, under the name of the cluster: the commands that need them find them by the
[current cluster](#several-clusters). `atlas cert` has only what concerns identities in a running cluster: `block`, `unblock` and
`blocked`.

The name of the cluster is in the CA's certificate, so every identity that the CA makes is of that
cluster, without saying it again.

Each part has its own key, made on the admin's computer with its folder. So the admin's computer has
every part's key until those folders are deleted. That is the price of not needing a way to ask for a
certificate from a server.

Making a folder for a master is the admin's decision that it may join: it takes the CA's key. So a
master joins by itself, without being approved again. Someone who steals a master's key can join, and
read the whole state; but with that key they could already command the workers.

## Setting it up

On the admin's computer:

```
atlas init prod alice
atlas connect 10.0.0.1:7400 prod
atlas master --create-config m1 --new-cluster
atlas master --create-config m2
atlas worker --create-config node-1
atlas manager supervisor --create-config services
```

`atlas connect` remembers where the masters of `prod` are, and makes it the current cluster: every
`atlas` command on this computer works on it, and every folder made after this is of it. It sends
nothing, so it works before any master runs. The commands that need the cluster check it when they
connect: a wrong address or certificate shows there.

`--new-cluster` makes `m1` the master that starts the cluster. Copy each folder and the `atlas` program to
its server, and start it there, in any order:

```
atlas master m1
atlas master m2
atlas worker node-1
atlas manager supervisor services
```

`m1` starts the cluster; the others keep trying until it is there.

### A master's addresses

A master has two addresses, each with a port of its own:

| Address | Option | Who uses it | How |
|---|---|---|---|
| Its address | `--listen`, `--address` | The other masters, the workers and the `atlas` command | Atlas's own binary protocol, also for Raft |
| Its API address | `--api`, `--api-advertise` | Managers | The [manager API](managers.md): HTTP |

Neither is worked out from the other: each is set on its own, and the list of masters has both.

Nobody has to type a master's address twice:

- **The master that starts the cluster** has the address that `atlas connect` remembers: the admin
  connects to where it will be. If `atlas connect` remembers none, or several, `--create-config
  --new-cluster` needs `--address`.
- **A master that joins** has the address from which it reaches the cluster, with the port that it
  listens on, as a worker has. `--address`, when its folder is made, says otherwise, as behind NAT.

A wrong address does no harm to the others. A new master gets a vote only once the leader has reached
it at that address, and it has caught up; until then it does not count for a majority.
`atlas masters` shows that it has no vote.

### A master's API address

- `--api` is where the master listens for managers: by default `127.0.0.1:7401`, on this machine only.
- `--api-advertise` is where managers reach it, which the master tells the others. Without it, that is
  the address in `--api`.

The two differ when managers cannot reach the master where it listens: behind NAT, or on a machine with
several interfaces that listens on all of them. An address that stands for every interface, such as
`0.0.0.0:7401` or `[::]:7401`, is a valid address to listen on, but not one to connect to: managers
cannot be sent there. So with such an `--api` a master does not start without `--api-advertise`, and
`--api-advertise` itself can never be one. A concrete address, such as `10.0.0.1:7401`, is advertised
as it is. In a settings file these are `api` and `api_advertise`.

Programs in containers that [look up a service](lookup.md) reach the masters here too, so for them a
master needs an `--api` on an address of the network, and a firewall that lets the nodes reach it.

Giving `--api-advertise` never changes where the master listens. Atlas checks only what it can see on
the machine itself, when a master starts and when `--create-config` makes its folder:

- `--api-advertise` is an address that can be connected to: not one for every interface.
- A master that listens on this machine only, as it does by default, does not advertise an address
  of another machine: nobody there could reach it.

Anything else is accepted, another address or port included. Whether managers can really reach the
advertised address depends on NAT, firewalls and routing, which Atlas cannot see, so it does not
guarantee that. A wrong one shows when managers cannot connect.

`atlas master --create-config` takes `--api` and `--api-advertise` too, and writes only what it was
given. Neither comes from `--address` or from `atlas connect`: those are about the other address. So a
master whose managers run on other machines needs both, such as:

```
atlas master --create-config m2 --api 0.0.0.0:7401 --api-advertise 10.0.0.2:7401
```

Without them the master listens for managers on its own machine only.

Every master has its own: two masters on one machine have different ports, and no master assumes that
another uses the same port as it does. Unlike its address, a master's API address may change: see
[below](#masters).

`m1` is not the leader for good. The masters choose one, and another when it fails; `atlas masters`
shows which. After the start, `m1` is a master like the others.

## Masters

A master keeps in its `cluster.json`, like the other parts, which instance of the cluster it belongs
to, and the masters it last heard of.

| The master has | It |
|---|---|
| A journal | Takes part, as it always has |
| No journal, and no instance in `cluster.json`, and `new_cluster` in its settings | Starts the cluster, once |
| No journal, and no instance in `cluster.json` | Asks the leader to join |
| No journal, but an instance in `cluster.json` | Has lost its journal: asks the leader to take part again |

So `new_cluster` counts only the first time. A master that loses its journal later never starts a second
cluster: it knows that it belongs to one.

Asking means: the master connects to the masters in its folder and in its `cluster.json`, is sent on
to the leader, and sends `JOIN` with the instance in its `cluster.json`, if any, where the other
masters reach it, and its API address. Where the others reach it is its `--address`, or else the
address that it connects from, with the port that it listens on. Its API address is always the one it
advertises: the leader refuses one that is not valid. It asks again every two seconds, until the leader
has taken it in. The leader decides:

| The master that asks | The leader |
|---|---|
| Is not a member, and has no instance | Adds it: a new master |
| Is a member, and has this instance or none | Has lost its journal: takes its vote away, in one change, and forgets what it had heard from it |
| Is not a member, and has this instance | Was removed: refuses it, see [removing](#removing) |
| Has another instance | Refuses it, as a worker would refuse such a master |

Adding is what Raft always does: the new master gets the journal, and a vote once it has caught up.
A member that has lost its journal gets its vote back in the same way. A member that has no vote and
has not caught up yet is left as it is: it is being caught up. Taking the vote away is one change,
not removing and adding again: a leader lost in between would leave the next one with a member of
this instance that is not a member, which it would refuse.

The leader keeps nothing about who asked. One change at a time: while another is under way, the
leader does nothing, and the master asks again. When another master starts leading, the masters that
have not been taken in ask that one. Nothing is done twice: a master that is a member already is not
added again. A master that is refused is told why, logs it, and asks no more.

Until it is in a committed list of members, a new master has no vote and does not count for a
majority. One of another cluster cannot join: Raft keeps clusters apart by their number.

### A changed API address

A master that starts with its journal does not ask to join, so it does not send `JOIN`. If the API
address that it advertises is not the one in its record, it tells the leader with `MASTER_API`, every
five seconds, until the committed list says so; when it leads itself, it makes the change. The leader
changes only that address, through Raft, as one change of the list of members, which every master
then has. Its vote and its address stay as they were. `JOIN` cannot be used for this: from a member it
means that the master has lost its journal, which costs it its vote.

A master's own address cannot change this way: see [left out on purpose](#left-out-on-purpose).

## Workers and managers

A worker joins by connecting to a master's address: the master adds its machine. Its certificate says
what it is.

A manager joins by subscribing through a master's API address, and gets an epoch: see
[managers](managers.md). It talks HTTP with the master directly, with no Atlas program in between, and
does for itself what that takes: TLS with its own certificate, following a master that does not lead
to the leader, and connecting again when the connection is gone.

### Where a manager connects

A manager has one master's API address in its settings: where it enters the cluster. That master
need not be on the same machine; a manager can run anywhere, on a laptop, on a machine with only a
worker, or outside the cluster.

1. The manager connects to that address.
2. If that master leads, the manager subscribes there.
3. If it does not, it answers `307 Temporary Redirect`, with the leader's API address in `Location`.
4. The manager follows that, and from then on talks with the leader directly.
5. When the leader changes or the connection is gone, the manager starts again at the address in its
   settings, and follows the redirect again.

That is all a manager knows of the masters. It keeps no list of them, and is not told one: the
leader's address comes with each redirect.

The supervisor takes that address as `--master ADDR`, or as `"master"` in its folder's
`config.json`. Without it it uses `127.0.0.1:7401`: a master on the same machine. Its folder gets an
address only when one is given:

```
atlas manager supervisor --create-config services --master 10.0.0.1:7401
```

A folder for a manager of your own gets it the same way, with `atlas manager --create-config batch
--master 10.0.0.1:7401`. That manager reads `config.json` itself: see [managers](managers.md#its-folder).

The price is on purpose: while the master at that address is down, the manager cannot connect
again, even if the other masters still have a quorum and a leader. Its containers keep running
meanwhile. Each deployment chooses what it needs:

- Give the manager the address of any master, and accept that it waits while that master is down.
- Or run another master of the same cluster on the manager's machine, and give the manager that
  one's address, on this machine only. It is reached as long as the machine runs, and sends the
  manager to whichever master leads. It is a master like the others, which joins the cluster as
  any master does: not a separate service, and nothing that Atlas requires.

This is about the whole cluster, not about managers: an additional master is a full voting member of
the cluster, and so changes its quorum. A cluster of four masters needs three votes for a majority,
and can do without only one master; one of five also needs three, and can do without two. Weigh that
against the cluster's availability before adding a master only to give a manager a reliable
connection.

A master's certificate does not name its addresses, which may change. Every master's certificate, in
every cluster, has the name `atlas-master`, and a manager checks it against that name and the
cluster's CA (`ca.pem`), whichever address it connects to. That is the same check as any HTTPS
client's, with the name given rather than taken from the address: `server_hostname` in Python,
`ServerName` in Go, `--connect-to` in curl. The CA is what tells clusters apart: a master of another
cluster has the same name, but not a certificate of this CA.

## Finding the masters

For workers and the `atlas` command, the addresses in their folder are only where they start to look.
Once a master has passed the [check of the instance](recovery.md#accepting-a-master), such a part
keeps the list of masters that the cluster has in its `cluster.json`, and uses that from then on, with
the addresses in its folder as well. A master sends the list with `WELCOME`, and again whenever it
changes. The list has both addresses of each master, so that `atlas masters` can show them.

Managers keep no such list: see [where a manager connects](#where-a-manager-connects).

A new list replaces the old one; addresses of masters that are gone are dropped. A master that is
refused never gets to send a list. The masters' own list is the one that counts: `cluster.json` only
remembers it.

The `atlas` command keeps its list in the same way, in `.atlas/clusters/NAME/cluster.json`, with
the address that `atlas connect` was given as where to start. It too follows a
[recovery](recovery.md) by itself, and refuses a master of an instance that does not follow its own.

`atlas connect prod --leave` clears the instance and the list of masters that the `atlas` command
remembers for `prod`, just as `--leave` does for a worker. A recovery does not need it. Use it only when
`prod` is to be another cluster, such as one that was started again with `--new-cluster`: until then,
every command refuses its masters. It removes nothing else: `prod` stays known, with the address to
start at, where its CA is, and the copy of your identity. The next command that reaches a master accepts
that master's instance, so run it only once the old masters are switched off.

## Removing

| To | Do | What happens |
|---|---|---|
| Remove a master | `atlas remove master m3` | Raft takes it out. It is refused if it asks again |
| Forget a lost machine | `atlas remove node node-1` | See below |
| Keep an identity out | `atlas cert block ID` | Its certificate is refused. Nothing else changes |

A master that was removed is refused because its `cluster.json` says that it belonged to this
instance. To let it join again, delete its journal and `cluster.json`: then it is new.

**Managers.** Removing a master changes nothing for managers that enter the cluster at another
master, also when the one removed is the leader: their own master sends them to the new leader. A
manager whose own master is removed can no longer enter there. Once that master knows that it was removed
([raft.md](raft.md)), it answers `410` with the code `removed`, and sends nobody on: it no longer knows
which master leads. Give that manager the address
of another master, in its `master` setting, and restart it; until then it keeps trying the old address, and its
containers keep running. This is the price of [one address](#where-a-manager-connects): a manager
keeps no list of masters, and does not look for one.

Blocking and removing are separate. A master that is blocked but not removed is still a member: it
counts as unreachable, so fewer other masters may fail. `atlas masters` warns about it.

`atlas remove node` works only while the worker is not connected. Its tasks become lost, with the
reason "the node was removed", never ended well. Who owns them does not change: each manager hears it
as with a lost machine, and the supervisor replaces its copies. If the same worker comes back, it is a
new machine, and it stops the containers of tasks that were lost, so nothing runs twice.

A worker that is removed still knows its instance. If the masters later lose everything, it would
report its containers to a [recovery](recovery.md). So remove machines that are gone, and also block
the certificate of one that may come back: blocks last through a recovery.

## After a recovery

Start the new master at an address that the parts know, if you can: then no address has to change. At a
new address, run `atlas connect NEW prod`, and put the new address in the `masters` of each part's folder, or
in the `master` of the supervisor. The
instance is checked as always: a new address lets no master skip that. The parts and the `atlas`
command accept the new instance by themselves, as the CA signed that it follows theirs; see
[recovery](recovery.md). Only a part that belongs to an instance off that chain refuses it, and has to
leave its own with `--leave`.

The other masters join the new instance again after deleting their journals and their
`cluster.json`, as new masters.

## Several clusters

One computer can have several clusters. The last `atlas connect` says which one is the current
cluster, and every command works on that one: `atlas nodes`, `atlas deploy`, and also
`--create-config`, which uses the CA and the masters of the current cluster. So a folder can never have
the CA of one cluster and the masters of another.

```
atlas init prod alice
atlas init staging alice

atlas connect 10.0.0.1:7400 prod        # remember where prod is, and make it current
atlas worker --create-config node-1     # of prod
atlas nodes                             # of prod

atlas connect 10.1.0.1:7400 staging     # current: staging
atlas worker --create-config node-1     # of staging
atlas connect prod                      # back to prod, known already
atlas connect                           # which clusters there are, and which is current
```

`atlas connect` tells an address by its port; anything else is the name of a cluster that it knows.

An admin whose identity was made on another computer says once where it is:
`atlas connect 10.0.0.1:7400 prod --tls bob-prod`.

The current cluster is the same in every terminal. Scripts that must not depend on it say which
masters they mean with `--master`, or `ATLAS_MASTER`.

## What is kept

| Where | What |
|---|---|
| The admin's computer | `ca-prod` for each cluster, where `atlas init` made it. In `.atlas`: which cluster is current; for each, where its masters are, a copy of the admin's certificate, and `cluster.json` |
| A master | Its folder, its journal (the members, with the address and the API address of each, and the state), and `cluster.json` |
| A worker | Its folder, and `cluster.json`: see [recovery.md](recovery.md#what-workers-and-managers-keep) |
| A manager with a folder | Its folder, and `cluster.json` with the instance and the generation it accepted last |

## Left out on purpose

- **Asking for a certificate from a server.** The folders are made on the admin's computer.
- **Approving each master.** Making its folder is the approval.
- **A fixed leader.** The masters choose one, as Raft does.
- **Moving a master to another address.** Remove it, and let it join again as a new one. Only its API
  address can change in place: the masters do not use it to reach each other.
- **Finding masters through DNS, multicast or the like.** One address that works is enough.
