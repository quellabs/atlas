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
| `atlas.record` | What the task is: its group, image, resources, ports and volumes. See [below](#when-the-masters-have-lost-everything) |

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

The last is deliberate. A master with an old journal does not know what was started since, and would
otherwise kill it.

## Which cluster it belongs to

The worker keeps in `cluster.json`, in its folder, which instance of the cluster it belongs to, and
only lets a master of that one lead it, or of one that follows it after a recovery. It also keeps
there where the masters of that instance are, so it finds them when they have changed since its
settings were made. A master that was
started with `--new-cluster` again leads a new cluster, which it refuses. `atlas worker FOLDER --leave`, while
the worker is stopped, makes it forget. See [recovery.md](recovery.md).

## When the masters have lost everything

If a node is new to the cluster and has tasks already, the masters must have lost all that they knew.
Then they take over what there is:

1. The master answers the worker's report with `RECORDS`.
2. The worker sends a `TASK_RECORD` for every task, from the label `atlas.record` of its container,
   and reports again. Docker stores that label when it creates the container, so every container
   that this version of Atlas made has it. It is Atlas's own description of the task, not Docker's
   of the container. A container without one that can be read is left alone, with a warning.
3. The master adds the tasks, with the ID and the owner that they had. Only then the node is up.

A manager that still knows what should run, like a supervisor, must not start it again before all
machines are back. So the master first waits for a minute (`--lost-after`) in which no node counts
as up. It does so if a worker comes with tasks, or a worker or manager with an epoch that this
cluster did not give, before any node is up.

What this does not do:

- **A node that comes back after that minute** is taken over too, unless another master leads by then, but its tasks may have been started
  elsewhere by then. The supervisor stops the copies that are too many. A job may run twice.
- **If every program was restarted too**, an empty node may come first, and nothing shows that there
  was a cluster before. Then there is no waiting.
- **The end of a task** is only known if its container is still there.
- A task that was still starting is given up.
- The label does not have the arguments, the environment or the health check of the task: these may
  contain a password, and programs that watch containers copy labels. The master does not need them,
  as it never starts a task a second time.

Nothing is asked of a node that has reported before, nor of any node once the cluster has a node that
reported, unless the master waited for it. What such a node has too many is left alone. Otherwise
someone with a stolen certificate of a worker could make up tasks of any manager.
