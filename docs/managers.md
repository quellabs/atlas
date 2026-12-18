# Writing a manager

A manager is a program that decides what runs on the cluster, and where. It can be written in any
language: it talks to a master's API, JSON over HTTPS. Nothing else is needed, no library either. A
complete example, which runs jobs until all are done, is [examples/batch.py](../examples/batch.py);
[examples/batch.php](../examples/batch.php) is the same in PHP.

The API follows the scheduler API of Apache Mesos: one long request on which the master tells
everything (the *stream*), and short requests that ask for something (*calls*). Atlas differs where it
was meant to: managers claim resources instead of being offered them, and a manager reaches the
cluster through one master address instead of ZooKeeper.

To see what a manager is told:

```
atlas dev        # leave this running; its master takes plain HTTP from this machine
curl -sN -d '{"subscribe": {"id": "look"}}' http://127.0.0.1:7401/api/v1/manager
```

## What a manager does

1. It **subscribes**, and reads the stream until `ready`. Then it knows everything there is.
2. It **claims** a place for its tasks: "this task, on that node". The first valid claim wins. If
   someone else was first, it chooses again.
3. It reads on: what becomes of its tasks, and everything else that changes.
4. When a task has ended, and it has stored what it wants to know of that, it says that it has
   **seen** it.

A task never starts again by itself. What to do when one ends, is up to the manager.

## Its folder

`atlas manager --create-config NAME` makes a folder `NAME` for a manager. Like the
folders of the other parts it takes the CA's key, so the admin makes it (see [setup](setup.md)):

| File | |
|---|---|
| `cert.pem`, `key.pem` | The manager's certificate and key. The certificate says its ID, `NAME` |
| `ca.pem` | The cluster's CA, which signs the masters' certificates |
| `config.json` | What follows |
| `cluster.json` | Written by the manager: where the masters are, and which instance of the cluster it belongs to. See [finding the leader](#finding-the-leader) |

```json
{
  "id": "batch",
  "tls": ".",
  "master": "127.0.0.1:7401"
}
```

The file is plain JSON, without comments, so that any language reads it. Change `master` to the API
address of one of your masters, unless the manager runs on the same machine as one.

| Key | |
|---|---|
| `id` | The manager's ID: the same as in its certificate |
| `tls` | The folder with `cert.pem`, `key.pem` and `ca.pem`, relative to this one. Without it, the manager uses plain HTTP, which a master only takes from its own machine (`atlas dev`) |
| `master` | One master's API address, where the manager enters the cluster the first time; without it, `127.0.0.1:7401` |

The manager reads this file itself. Atlas does not start or watch it: start it as you start any
program, with systemd, in a container, or by hand. The supervisor reads the same keys from its own
folder. A manager should skip keys that it does not know.

## Connecting

Every request is a `POST` to `/api/v1/manager` of a master, with a body of JSON. The same port
serves the masters' [web page](web.md), whose requests a master passes on to
the leader; a manager's are never passed on.

**TLS.** The manager connects with its certificate, and checks the master's against `ca.pem` and the
name `atlas-master`, whatever address it connects to: every master's certificate has that name, so
that a master can move without new certificates. A master without TLS (`atlas dev`) takes only
connections from its own machine.

**The leader.** Only the master that leads answers. Another one answers `307`, with the leader's API
in `Location`, such as `https://10.0.0.2:7401/api/v1/manager`; the manager follows it, and sends its
calls there too. While no master leads, the answer is `503` with the code `no_leader`: try again a
moment later.

### Finding the leader

The address in `config.json` is only the first way in. Once subscribed, the manager asks the leader
where all masters are:

```
GET https://10.0.0.2:7401/api/v1/masters

{"masters": ["10.0.0.1:7401", "10.0.0.2:7401", "10.0.0.3:7401"]}
```

It keeps that list in `cluster.json` in its folder, `{"masters": [...]}`, and asks again every ten
minutes or so, as masters may be added, removed or moved. When its connection is lost, it tries the
leader it was with, then the address in `config.json`, then the others in the list, in turn, until
one answers; one that does not lead sends it on to the one that does. So it finds the leader while
any master of the list answers, also after it was restarted. The list is only where to look: the
masters keep the real one, and a wrong address costs one try.

A master that was [removed](setup.md#removing) from the cluster answers `410` with the code
`removed`, and sends nobody on: the manager tries the next one. A new master that has not joined the
cluster yet answers the list with `503` and the code `joining`: it knows neither the masters nor
which one leads, so the manager keeps the list it has and asks another one. Only a manager that knows no other
master, because it never got the list, needs the address of another one in `config.json`.

The supervisor does all this; a manager of your own should too. `cluster.json` may hold more, such as
which instance of the cluster the manager belongs to (see [recovery](recovery.md#managers-that-use-the-api)):
keep what you do not know when you write it.

## Subscribing

```json
{"subscribe": {"id": "batch", "epoch": 7, "standby": true}}
```

| Key | |
|---|---|
| `id` | The manager's ID. With TLS it is the certificate's, and may be left out; another one is refused |
| `epoch` | Left out by a new instance of the manager. One that subscribes again, after a lost connection, gives the epoch that it was told, and goes on as the same instance |
| `standby` | `true`: if another instance of this manager is connected, wait instead of taking over |

The answer is `200`, and a stream of events: lines of JSON (`application/x-ndjson`), each an object with
one key. The first is `subscribed`:

```json
{"subscribed": {"stream": "4f0c...", "id": "batch", "epoch": 7, "cluster": "prod",
                "instance": "9a3e5b7c1d2f4a6b", "generation": 0, "history": ["9a3e5b7c1d2f4a6b"]}}
```

`stream` names the stream in calls. `epoch` is this instance's. `instance`, `generation` and `history`
say which instance of the cluster the master leads; a manager that keeps state should check them as in
[recovery](recovery.md#managers-that-use-the-api).

There is only one instance of a manager at a time. A new one (without `epoch`) takes over: the master
ends the other's stream. With `standby` it waits instead: the answer is `409` with the code `busy`,
and `where` says from which address the other one is connected. It tries again a while later, and gets
in once the other is gone.

| Refused | | |
|---|---|---|
| `400` | `invalid` | The body is not valid |
| `403` | `denied` | The certificate is not a manager's, it is blocked, the ID is not its own, or reserved |
| `409` | `busy` | Another instance is connected, and this one stands by |
| `409` | `fenced` | Its `epoch` is out of date: a newer instance has taken over. This is final |
| `410` | `removed` | This master was removed from the cluster. Try the next master in the list |
| `503` | `no_leader`, `stopping` | Try again later |
| `505` | `http_version` | The request is in HTTP/1.0. The stream is sent in chunks, which need HTTP/1.1; calls may be in HTTP/1.0 |

A refusal is `{"error": {"code": "...", "message": "...", "where": "..."}}`; `where` only when there
is one.

## What it is told

| Event | |
|---|---|
| `{"subscribed": {...}}` | The first. Everything follows, also after subscribing again |
| `{"node": {...}}` | A node, as it is now |
| `{"task": {...}}` | A task, as it is now; also those of other managers |
| `{"manager": {"id": "batch", "status": "connected"}}` | Every manager that the cluster knows, this one too, and what the leader knows of it: `connected`, `away` or `removed`. It comes before `ready`, and again whenever one connects, disconnects or is removed. See [whether a manager is connected](#whether-a-manager-is-connected) |
| `{"document": "..."}` | Its [document](state.md#documents), if it has one, and again when it changes |
| `{"recovery": {"generation": 2, "state": "recovering"}}` | Only in a cluster that was [recovered](recovery.md): whether claims are refused until an admin says that it is done (`recovering`), or not any more (`done`). It comes before `ready`, and again when it changes |
| `{"ready": {}}` | That was everything. From here on, what changes |
| `{"claim": {...}}` | The answer to a claim |
| `{"log": {"task": "job-1", "text": "..."}}` | What a task has written; or an `error` instead of the `text` |
| `{"heartbeat": {}}` | Every 15 seconds, so that the manager knows that the master is there |
| `{"error": {...}}` | The last event: why the master ends the stream |

A manager should skip events and keys that it does not know.

A node:

```json
{"node": {"id": "node-1", "status": "up", "os": "linux", "arch": "amd64", "cpu": 4.0, "memory": 8000000000,
          "free": {"cpu": 3.5, "memory": 7000000000}, "attributes": {"rack": "a"}, "volumes": ["data"], "ports": ["8080", "53/udp"],
          "address": "10.0.0.1"}}
```

`status` is `up`, `down`, `lost`, `removed` (a person said that the machine is gone, with `atlas remove node`; it is up again if it comes back) or `unverified` (after a recovery its worker cannot show where its containers come from, and an admin has to decide: see [recovery](recovery.md#workers-that-cannot-show-where-they-come-from); its tasks are not lost); tasks can only be placed on a node that is up. `cpu` is in CPUs,
`memory` in bytes. `attributes` are what its worker's settings say about it
([worker.md](worker.md#attributes)); a manager may choose nodes by them, and the master does not. `volumes` are those that it offers, `ports` those that are taken. `address` is where other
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

The last event says why the stream ends: `fenced` (another instance has taken over; this one should
stop), `replaced` (this instance has subscribed again, on another connection; this stream is no
longer needed, and the manager goes on with the newer one), `denied` (its certificate has been blocked), `not_leader` (this master leads no more;
`where` is the new leader's API, if it is known), or `removed` (this master was removed from the
cluster; it answers `410` from now on, and the manager tries the other masters). Without a last event the connection was lost.

## What it can say

A call is a `POST` to the same path, at the master that the stream comes from, with the header
`Atlas-Stream-Id` set to the stream's ID. Its body is an object with one key:

| Call | |
|---|---|
| `{"claim": {"id": 1, "tasks": [...]}}` | Start these tasks |
| `{"stop": "job-1"}` | Stop one of its tasks |
| `{"seen": "job-1"}` | It knows how this task ended, so the cluster may forget it |
| `{"log": {"task": "job-1", "lines": 100}}` | What has this task written last? One at a time |
| `{"document": "..."}` | Keep this text, at most 512 KiB. The masters store it, so it survives any machine |
| `{"status": "..."}` | What it says of itself, for the [web page](web.md), at most 64 KiB. See [status](#status) |

The answer is `202`: the call was taken, and what becomes of it comes on the stream. Or it is refused
at once:

| Refused | | |
|---|---|---|
| `400` | `invalid` | The call is not valid, such as a claim without an `image` |
| `403` | `denied` | The stream is another manager's |
| `404` | `no_stream` | There is no such stream here. It has ended, or this master does not lead any more: subscribe again |
| `409` | `busy` | It asks for the output of a task while it waits for that of another |
| `429` | `too_many` | 1024 claims of this stream wait for an answer |

### Status

A manager may say how it is doing, for people: the [web page](web.md) shows it. It is any text, at
most 64 KiB, and replaces the one before. The masters do not look inside, and do not store it: only
the leader keeps the last one, in memory, with when it came. A new leader has none, so a manager
publishes it again when it connects, and whenever it changes. Only the manager itself can publish
its own.

The page knows one format, which the supervisor publishes; a manager of your own that has services
can publish the same, and its services are shown as the supervisor's are:

```json
{"format": "atlas.services/1", "file": false, "applied": "5429f5710a7e3c21", "refused": "",
 "services": [{"name": "web", "image": "nginx", "count": 2, "running": 2, "kind": "well", "text": "running"}]}
```

`applied` is the hash of the [document](state.md#documents) that it uses, as the masters give it
on the page (64-bit FNV-1a of its bytes, as 16 hexadecimal digits), or empty if it uses none;
`refused` is why it did not use a later one. `file` is true if it reads its services from a file,
so that they cannot be changed on the page. `kind` is `well`, `busy` or `stuck`.

### Claims

```json
{"claim": {"id": 1, "tasks": [{"id": "job-1", "node": "node-1", "image": "busybox", "args": ["echo", "hi"], "cpu": 0.5, "memory": "64m"}]}}
```

The claim's `id` is a number above 0, new for each claim of this instance of the manager. A task needs
an `id`, a `node` and an `image`. It may have a `group`, and all that a [service](services.md) may have:
`cpu`, `memory`, `args`, `env`, `ports`, `mounts`, `stop_timeout` and `health`. Memory may be a number
of bytes too.

Several tasks in one claim start together, or not at all. With
`"unless": [{"node": "node-1", "group": "web"}]` the claim only counts if this manager has no task in
that group on that node.

The answer comes on the stream, with the same `id`:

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

Accepted means that the place is taken. What becomes of the task comes as `task` events.

## When something fails

**The connection.** The stream ends, or nothing comes for longer than a few heartbeats: about a minute, as the
supervisor waits. The manager subscribes again, at the address in its `config.json`, with its `epoch`, and
gets everything again after `subscribed`. A claim whose answer did not come may be sent again with the
same `id`: it starts nothing twice. One that was accepted is accepted again; one that was refused is
decided again, and may now be accepted. The answer may then lack the `task` that it is about.

**The manager.** When it ends, its tasks keep running. When it starts again, as a new instance, it gets
all its tasks, also the ones that ended meanwhile, as long as it has not said that it has seen them. So
it only needs to store what it wants to keep.

**All masters.** After a [recovery](recovery.md#what-managers-are-told) the master knows only the
tasks whose containers are still there. A task that the manager started, and that is not in the list,
is *unknown* while its node is not up: its machine may still be running it. Once its node is up, it is
*absent*: its container is gone, and how it ended is not known. Only a manager that keeps what it
started can tell these apart; [examples/batch.py](../examples/batch.py) does.

**Two with one ID.** The newest takes over, and the stream of the other ends with `fenced`. One that
subscribes with `standby` waits instead, until the other is gone. An instance that subscribes again
with its own epoch, because its connection broke before the master noticed, is no other instance:
its old stream ends with `replaced`.

## Whether a manager is connected

The `manager` events say what the leader sees of its own connections, nothing more:

| Status | |
|---|---|
| `connected` | The leader has an open connection to it: its stream |
| `away` | The cluster knows it, from an earlier connection or a document, but the leader has no connection to it. Its process may still run |
| `removed` | An admin [removed](#listing-and-removing-managers) it, and it has not connected since. It stays known as removed; once a new instance connects, it is `connected` again |

The leader notices that a manager has gone only when its connection closes:

- A manager that ends, or whose process dies, is `away` at once: its operating system closes the connection.
- A machine that cannot be reached any more, or a network that fails, is noticed when the leader's
  writes fail. The leader writes a heartbeat every 15 seconds, and sets no TCP keepalive, so that is
  when the operating system gives up on resending: on Linux, with its default settings, after about
  15 minutes.
- A manager that hangs on a machine that still answers stays `connected`, however long it hangs. Its
  stream is only ended when more than 16 MiB that it has not read waits for it.

After a new leader, every manager is `away` until it has connected to that leader. A status says
nothing about who leads, and does not replace redirects, epochs or fencing: a manager acts only on
what its own connection is told.

## Versions of the API

The path says which version a manager speaks: `/api/v1/manager`. Within version 1, changes only
add: fields, events and calls. A manager ignores fields and events that it does not know, and keeps
working. A change that would break managers comes as `/api/v2/manager`, and the masters still
answer `/api/v1/manager` for one more release after that: the time that a manager's operator has to
move. Atlas does not upgrade a manager of your own, and does not wait for it when it upgrades
itself ([upgrading](upgrade.md#who-is-upgraded)).

## Listing and removing managers

```
atlas managers                 # those that are connected, or have something in the cluster
atlas remove manager batch
```

A manager that is gone for good leaves its tasks running. Removing it stops them, and the masters
forget its document, its status, and how its tasks ended. **This cannot be undone.** For the supervisor that means all
its services. The masters keep its ID, as `removed` in the [`manager` events](#whether-a-manager-is-connected).

It has to be stopped first: a manager that runs would start everything again. If an instance of it is still running
somewhere, cut off from the cluster, it is refused when it returns. A new one may connect as if it
had never been there before. To prevent that too, [block its certificate](security.md#blocking-certificates):
`atlas cert block batch`.
