# Names

`atlas manager names` lets containers find each other: it is a DNS server that knows where services run.
How to set it up is in the [README](../README.md#names).

```
db.services.atlas         the service "db" of the manager "services"
```

It is a manager like any other. It watches the cluster, claims nothing, and has no rights that others
lack. The masters do not know what it does, and the workers only tell Docker which DNS servers
containers should ask. So it can be replaced by one of your own, for instance one that tells an
existing DNS server what it knows: all that it goes by is in [managers.md](managers.md#what-it-is-told).

Containers connect to each other directly. Nothing passes through Atlas, so connections do not notice
when a part of it is restarted.

## What it answers

A name stands for a group of tasks, such as the copies of a service. It leads to the machines on which one of them

- is running, has not been asked to stop, and is healthy if it has a health check;
- has a port that others can reach: one without `/local`.

They must be machines that are connected. If none is, those that have lost their connection less than a minute
ago count too (as long as `--lost-after` of the masters says), so that a service does not
disappear while a worker is restarted. After that their tasks are lost, and have no name either.

| Question | Answer |
|---|---|
| A name | IPv4 addresses, 25 at most, in random order |
| A name without such a machine, or a question about anything else than IPv4 | No addresses (`NOERROR`) |
| Another name that ends in `.atlas` | There is no such name (`NXDOMAIN`) |
| One that ends in `.atlas`, when it has not heard from a master for too long | Ask someone else (`SERVFAIL`) |
| All other names | Whatever the servers in `forward` say |

Names that end in `.atlas` are never passed on. The last part is `atlas` in every cluster, whatever that is
called, so the same settings work in a test and the real one.

A name exists once there has been a task for it. It is not told about services, only about tasks, so the
name of a service that was removed goes on to exist, without addresses, until it connects to a master
again and that does not remember the tasks any more.

A name says at which machines, not at which port. If a service or its manager has a dot in its name, it cannot be
found this way: two could have the same one.

## When something changes

**A service moves.** New lookups give its new machine. Programs may remember an answer for five seconds
(`"ttl"`). Connections that are open do not move: programs have to connect again, as when a server restarts. One
that looks up a name only once, as nginx does by default, has to be restarted.

**One of the two servers fails.** Containers ask the other. If the first one does not answer at all, each
lookup takes a second longer until it is back.

**Both fail.** Containers cannot look up any name, also not on the internet. What is connected stays
connected. So put them on different machines, that do not fail together.

**The masters are away.** It goes on with what it last knew, for an hour (`"stale"`, in seconds; 0 means
forever). After that it does not answer questions about `.atlas`, but still passes on others. When it connects again, it uses
what it knew until it has been told everything.

That hour is a compromise. While *all* masters are away nothing moves, and what it knows is right.
But if only this server is cut off, a service may move without it noticing, and another one may get that machine and
port: programs would then connect to the wrong service. Shorten the time if that is worse
for you than no answer.

## Who may ask

It passes on questions, so it must not do that for everybody: such servers are used to attack others. It
only answers

- the machines of the cluster, by the [address](worker.md#its-address) that it knows of them. Questions of
  containers elsewhere come from there;
- private addresses (such as `10.x`) in a network that its own machine is in. Containers on that machine are in
  one.

Others get no answer at all. A firewall is still a good idea: nobody outside needs port 53.

Names are not secret: whoever may ask can find out which services there are. And what containers send to each other is not
encrypted, unless they do so themselves.

A question that comes back from a server that it was passed on to is dropped. So if two pass questions on to each
other by mistake, they do not go round.

## Settings

| In `config.json` | |
|---|---|
| `listen` | The address at which it is asked. On Linux, port 53 takes root, or the permission `CAP_NET_BIND_SERVICE` |
| `forward` | The servers for other names, four at most. If one does not answer, the next one is asked |
| `ttl` | For how many seconds programs may remember an answer; default 5 |
| `stale` | For how many seconds it goes on without a master; default 3600 |

Why must `forward` be given? The machine's own settings may lead to a server that asks this one.

## What it does not do

- **Say at which port** something is (`SRV`), or know IPv6.
- **Spread the load.** The order is random, and what programs do with that is up to them.
- **Work with `atlas dev`**, whose machine has no address that containers can use.

## Not tested yet

So far it has only run on one machine. Before relying on it, this has to be tried on at least two
real ones:

- A container on each finds and reaches a service on the other.
- A service moves from one to the other, and is found there.
- One of the two names servers stops, and comes back.
- Both stop, and come back.
