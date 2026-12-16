# Services

`atlas manager supervisor` runs the supervisor for services. It is told what should run, as JSON, and keeps
it that way.

```jsonc
{
  "services": {
    "web": {
      "image":  "nginx:1.29",
      "count":  3,               // how many copies; default 1
      "cpu":    0.5,             // default 0.1
      "memory": "256m",          // default "64m"
      "args":   ["nginx", "-g", "daemon off;"],
      "env":    { "NAME": "value" },
      "ports":  ["8080:80", "53:53/udp", "8081:81/local"],
      "mounts": ["data:/app/storage", "config:/etc/app:ro"],
      "stop_timeout": 60,        // seconds; default 10
      "overlap": false,          // replace a copy only once it is known to be gone; default true
      "health": { "command": "wget -qO- localhost", "every": 10, "grace": 30 },
      "restarted": "2026-12-16T10:00:00Z", // any text; a change replaces every copy
      "nodes":  ["disk-1", "disk-2"] // the only nodes it may run on; default: any
    }
  }
}
```

A description with a mistake in it, also a name it does not know, changes nothing: it is
reported, and the services stay as they were.

## Deploying

```
atlas deploy services.json    # run these services
atlas status                  # how they are doing
atlas services                # print what was deployed
```

The masters store the description, so it survives any machine, and the supervisor can run
anywhere. They do not know what it means: to them it is a text for the supervisor with the ID
`services`. `atlas deploy` is what checks it for mistakes.

After storing it, `atlas deploy` watches until everything has run well for five seconds, or
something has been stuck for ten. It works that out by itself, from the description and the state
of the cluster, as `atlas status` does: the supervisor reports nothing. That one supervisor is
connected is all it asks the masters.

A file holds *all* services. `atlas deploy` does not stop one that it leaves out by accident: it
names the services that are deployed but not in the file, deploys nothing, and stops. With
`--prune` they are removed, and their copies stopped. So stopping every service is
`atlas deploy --prune` with a file of `{ "services": {} }`.

If someone has changed the services on the [web page](web.md#the-page-and-servicesjson), `atlas deploy` does not undo that by
accident: it shows what differs, and stops, unless the file was made from the latest one, or
`--replace` is added. `--replace` does not remove services: that still takes `--prune`.

The two checks are separate. A file that only leaves out services needs `--prune`, one that only
undoes changes made on the page needs `--replace`, and one that does both, such as a file without a
service that was added on the page, needs both. What `atlas deploy` prints says which.

For trying things out, `atlas manager supervisor --services FILE` reads a file of its own instead, and looks every
second whether it has changed. What was deployed then does not count.

## A spare supervisor

While the supervisor is away, everything keeps running, but nothing is replaced. So start it
on two machines:

```
atlas manager supervisor services
```

This is the folder from `atlas manager supervisor --create-config services`, whose settings say
`"standby": true`. They have the same ID, and the same certificate. One does the work; the other waits until that
one is no longer connected, and takes over. The first, when it returns, becomes the spare one.
They may also trade places when another master starts to lead. Nothing that runs notices.

Without `--standby`, a new instance takes over at once and the older one stops.

- A port with `/local` can only be reached from the machine the copy runs on, for instance by
  a reverse proxy there. Without it, Docker publishes the port to the whole network.
- A mount is `VOLUME:PATH`: a volume that some node offers, and where the container sees it.
  With `:ro` the container cannot change it. See [the worker](worker.md#volumes).
- `stop_timeout` is how long a copy gets to stop by itself before it is killed; an hour at most.
- `health` is explained [below](#health-checks).
- `overlap` is explained [below](#updates).
- `restarted` is any text. When it changes, every copy is replaced, as after any other change:
  that is how **Restart** on the [web page](web.md#changing-a-service) works, which sets it to the
  time. It can be left out.

- `nodes` lists the only nodes the service may run on, by the names the workers have (as
  `atlas nodes` shows them). Leave it out to let it run on any node. See [below](#on-particular-nodes).

## How it works

It compares what should run with what does run, takes one step towards it, and looks again. It
remembers nothing that matters: if it crashes or restarts, it looks at the cluster and carries
on. What it started keeps running.

A task is called `SERVICE.HASH.COPY`. The hash is of the service's description, which is how a
copy that is out of date is recognized.

It makes one claim at a time, so that each one can see what the one before it took.

## Where copies go

Only to nodes that have all the volumes the service mounts, its ports free, and room for it. Of those, to the
one with the fewest copies of that service, and if that is a tie, the most free
memory. Two copies that need the same port cannot share a node. A node that turned out to have
no room is left alone for 10 seconds.

If no node will do, the service waits, and `atlas status` says why.

### On particular nodes

Usually a service says only what it needs, and any node that has it will do. When one machine is
different, such as the one with the large disk, a licence that is tied to it, or a place in a
particular network, `nodes` keeps a service to it:

```jsonc
"reports": { "image": "reports:2.1", "nodes": ["storage-1"] }
```

The copies then run only on the nodes that it lists, and go there by the same rules as above. It is
a requirement, not a preference: while none of them will do, the copies wait, even when other nodes
have room, and `atlas status`, and so `atlas deploy`, say why and name the nodes, such as
`waiting: none of its nodes is connected (storage-1)`. A node in the list that is not part of the
cluster is not an error: it may be added later.

Two copies that need the same port cannot share a node, so a service with ports and `"count": 3`
needs three nodes in its list; with fewer, the rest of the copies wait.

`atlas deploy` warns about both, without stopping the deploy: a service with ports that has more
copies than nodes, whose other copies can never run, and a node in a list that the cluster does not
know, which may be added later. The second needs the state of the cluster, so `--no-wait` does not
give it.

The list is part of the service's [hash](#how-it-works), so changing it replaces the copies one at a
time, as any other change does, and moves them to the nodes that it lists now. Its order does not
matter.

## Updates

Copies are replaced one at a time: stop one, start another, wait until it has run for 5 seconds
and is healthy, and go on to the next. If any copy is not well, nothing more is stopped. So a bad version costs
one copy, and the others keep working.

There are never more copies than wanted. A copy that is stopping counts as one until it has
really ended, so its replacement starts only then, however long that takes. If its node is
disconnected, nobody knows whether it has ended, and the replacement waits until it has been
declared lost. From then on the two could overlap: a lost node may still be running the old one.
That is better than too few copies for most services. For one where two copies at once do harm, say
`"overlap": false`: then a copy that was lost with its node is replaced only once the node is back,
when its worker stops the copy, or has been removed with `atlas remove node`. Until then the service
is stuck, and `atlas status` says why. After a [recovery](recovery.md#what-managers-are-told) without
a journal it cannot hold a copy that nobody knows of: one on a machine that has not reported.

It does mean that there is one copy fewer during an update. A service with a single copy is
briefly away.

## Copies that keep failing

The next attempt waits 1 second, then 2, 4, and so on up to a minute. A copy that lasts 5
seconds resets this. A copy that is lost with its node does not count: that is not the service's
fault.

## Health checks

| `health` | |
|---|---|
| `command` | Succeeds, inside the container, if the copy works. Text is for `/bin/sh`; an array is a program and its arguments, for images without a shell |
| `every` | Seconds between checks; default 10. A check that takes longer has failed |
| `grace` | Seconds that a copy gets to start up; default 30. Until it has been healthy once, failures do not count for this long |

`"health": "command"` is short for an object with only that. Three failures in a row make a copy
unhealthy. A copy that becomes healthy sooner does not wait for its grace to end.

Docker carries out the check, the worker reports the outcome, the masters store it, and the
supervisor acts on it:

- An unhealthy copy is replaced. This counts as a failure, as above, unless it had run for ten
  minutes.
- Only one at a time. If all copies fail at once the cause is often elsewhere, such as a database,
  and stopping all of them would not help. So a check is best limited to what the copy itself can
  do.
- If another copy is missing, the unhealthy one is kept, because it may still do something; unless
  there is no room for the missing one.
- In an update, a new copy has to be healthy before the next old one is stopped.

A check that an image brings along itself (`HEALTHCHECK`) is ignored.
