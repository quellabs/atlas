# The worker

`atlas worker` runs on every node. It talks to Docker through its socket (a named pipe on
Windows), and to the master.

## Containers

Each task is one container, called `atlas-OWNER-T-ID`. It has the task's CPU and memory
limits, its environment and its ports, and these labels:

| Label | |
|---|---|
| `atlas.cluster` | The cluster |
| `atlas.node` | The node |
| `atlas.owner`, `atlas.task` | The task |
| `atlas.check` | It has a health check |

A worker that starts looks for containers with its cluster and node in their labels, and
takes them over. So the worker can be stopped, upgraded or crash without a task noticing.
The worker touches no other containers.

## Starting

1. Create the container.
2. If Docker does not have the image: ask the master for the
   [login](security.md#logins-for-registries) that it takes, if there is one; pull it, and create the
   container again.
3. Start it.

If any of these fails, so does the task, with Docker's explanation as its message. A task
that is stopped while it starts is given up at the next step.

## Volumes

A volume is a file or directory of the node that tasks may use, under a name:

```
atlas worker --volume quelize-data=/srv/quelize/storage --volume quelize-config=/srv/quelize/config
```

The worker reports the names, so every manager can see which node has what (`atlas nodes`
shows it too). The master refuses a claim for a node that lacks a volume. The paths stay with
the worker: nobody else has to know them, and a task can get at nothing that was not offered.

- Several tasks can use the same volume at once.
- What is in a volume survives the container.
- A path that does not exist is not created: the task fails, and says so.
- **Atlas copies nothing.** Two nodes should only offer the same name if they really have the
  same files, because a service may be moved from one to the other.

The options are read when the worker starts. Restarting it stops no tasks.

## Its address

The worker tells the masters where other machines reach it: at the address that it uses to reach the
leading master. Whoever watches the cluster can see it; the [names](names.md) are made of it.

A machine whose worker reaches the master at 127.0.0.1 has no such address, and one behind address
translation has the wrong one. Then say what it is, in the worker's `config.json`:
`"address": "10.0.0.5"`.

## Looking up names

With `"dns": ["10.0.0.1", "10.0.0.2"]`, containers ask those servers for names, instead of the ones that
the machine uses; see [names](names.md). They go on to the next one after a second of silence, where
many programs would otherwise wait for five. A container keeps what it was started with.

## Noticing what happens

Every two seconds the worker asks Docker for its containers and compares them with what it
thinks is running. Docker can also report changes as they happen, but such a report can be
missed; a comparison cannot be. A container that has stopped is looked at for its exit
code. One that is gone means the task is lost.

Docker's list also tells how the health check of a container went. Only a change is reported.

If Docker itself does not answer, the worker changes nothing and keeps trying.

## Ending

A task that is asked to stop gets the time that its description says, 10 seconds by default.
Docker kills it when that is over. The time is part of the container, so a restarted worker
keeps to it as well.

A task that ends is reported to the master. The container stays for 10 minutes (`--keep`),
so that people can look at its logs.

Until the master has answered `TASK_FORGET`, which means that the end is on record, the
worker keeps reporting it after every connect. So no exit is ever missed, whatever crashes in
between.

## Output

`atlas logs` asks the leading master, which asks the worker of the task's node, which asks Docker.
The answer goes back the same way, at most 512 KiB. Nothing of it is stored. Once the container has
been removed its output is gone.

## When the worker is on its own

Without a master, tasks keep running and the worker keeps trying to connect. When it succeeds
it reports everything, and the master answers what it wants done:

| The worker has | The master says |
|---|---|
| A task that is in order | Nothing |
| A task that was declared lost, or is somewhere else | Stop it |
| A task that has ended, and is on record | Forget it |
| A task the master does not know | Nothing; it logs a warning |

The last is deliberate. A master that lost its journal knows no tasks at all, and would
otherwise kill everything in the cluster.
