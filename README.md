# Atlas

Atlas makes a group of machines look like one large computer, which runs Docker containers. You
describe what should run. Atlas finds a machine with room, starts it there, and replaces it when the
container or the machine fails. For other kinds of work, such as batch jobs, you can write a program
of your own that decides what runs, in any language.

It is one program, written in C, with no database or coordination service to install next to it. Linux is the main
platform; Windows works too.

- [Atlas in plain words](#atlas-in-plain-words): the master, the worker and the supervisor
- [Where the ideas come from](#where-the-ideas-come-from): Mesos, Omega and others
- [How it fits together](#how-it-fits-together)
- [Building](#building)
- [Trying it on one machine](#trying-it-on-one-machine)
- [Setting up a cluster](#setting-up-a-cluster)
- [Running services](#running-services)
- [The web page](#the-web-page)
- [Your own managers](#your-own-managers)
- [Daily operation](#daily-operation)
- [When something fails](#when-something-fails)
- [What it does not do yet](#what-it-does-not-do-yet)

## Atlas in plain words

Think of a small company:

- **The master is the office.** It keeps the books: which machines there are, what runs where, and
  what you asked for. It runs nothing itself.
- **The worker does the work.** There is one on every machine, and it starts and stops the containers
  there.
- **The supervisor sees to it.** It keeps comparing what you asked for with what is running, and
  asks the master to fix any difference.

You do not give these three any work directly. You start them once, leave them running, and use
commands like `atlas deploy`.

The supervisor is one *manager*: a program that decides what runs, and where. There can be others
next to it, for other kinds of work: see [your own managers](#your-own-managers).

### Starting them

On a single server, this is everything:

```
atlas master --new-cluster
atlas worker --volume app-data=/srv/app/storage
atlas manager supervisor
```

Each keeps running, so use three terminals, or let Linux
[start them at boot](#5-after-a-restart-of-the-server). `--new-cluster` is only for the first time: it
creates a new, empty cluster. `--volume` offers a directory of this server to containers.

For a second server you only start another worker there, pointing to the master. Once there is more
than one machine, each part also needs a certificate: see [setting up a
cluster](#setting-up-a-cluster).

### Using it

You write down what you want in `services.json`:

```json
{ "services": { "web": { "image": "nginx:1.29", "count": 2 } } }
```

Then you run `atlas deploy services.json`, and this happens:

1. The **master** stores your file and passes it to the supervisor.
2. The **supervisor** sees that you want two copies and none are running. It picks a machine for each
   and tells the master: "one copy on server 1, please".
3. The **master** checks that there is room, and tells the **worker** on that machine.
4. The **worker** starts the container with Docker, and reports that it is running.

If a container crashes that night, its worker reports it, the supervisor sees one copy instead of two,
and it starts another. You do not have to do anything.

If the master, a worker or the supervisor stops, your containers keep running. But while the master
or the supervisor is gone, nothing that crashes is replaced. That is why a serious cluster has three
masters and a spare supervisor.

## Where the ideas come from

Atlas looks like Apache Mesos from the outside and makes its decisions the way Google's Omega did.

### From Apache Mesos: the shape

Mesos treats a group of machines as one pool of CPU and memory. Its masters only look after the
pool. *What* should run is up to separate programs, which Mesos calls frameworks. Atlas keeps this:

| Mesos | Atlas |
|---|---|
| Master | `atlas master` |
| Agent on every machine | `atlas worker` |
| Framework, such as Marathon | `atlas manager supervisor`, or a [manager of your own](#your-own-managers) |
| A machine says what it has, a framework what it needs | The same |
| Tasks survive a restart of the agent | The same |

### From Google Omega: how decisions are made

Here Atlas leaves Mesos. In Mesos the master **offers** resources to one framework at a time. That
framework sees only what it was offered, and while it makes up its mind the others cannot have it.

Omega turned this around, and so does Atlas. Every manager sees the **whole cluster**, decides for
itself, and hands in a **claim**: "task X on machine 3". The master checks the claim against the
cluster as it is at that moment. If someone else was first, the claim is rejected and the manager
tries again.

| | Mesos | Omega and Atlas |
|---|---|---|
| A manager sees | What it is offered | Everything |
| While one is deciding | Its offers are held back from others | Nobody waits |
| Two want the same room | Cannot happen | The first claim wins, the other retries |

This is *optimistic*: conflicts are allowed to happen, because they are rare and cheap. What differs
from Omega is who does the checking. Omega's managers worked on a shared store; in Atlas the
master decides on each claim, so its rules hold whatever mistake a manager makes: no machine
overfull, no port used twice, no task without its volumes.

### From elsewhere

| Idea | Known from | In Atlas |
|---|---|---|
| Several masters that agree | Raft, by Ongaro and Ousterhout | Built in. Mesos needs ZooKeeper to choose its leader |
| Say what you want, and let a program keep comparing that with what there is | Borg and Kubernetes | How `atlas manager supervisor` works |
| A number that goes up with each new holder of a name, so that an old one is recognized | Google's Chubby | Every manager and worker has such an *epoch* |
| Containers | Docker | Docker does the actual running |

### What is left out on purpose

Mesos and Omega were made for thousands of machines shared by many teams. Atlas has no quotas, no
fair division between managers, and no priorities.

Papers: [Mesos](https://www.usenix.org/conference/nsdi11/mesos-platform-fine-grained-resource-sharing-data-center)
(Hindman and others, 2011), *Omega: flexible, scalable schedulers for large compute clusters*
(Schwarzkopf and others, 2013), and [Raft](https://raft.github.io/) (Ongaro and Ousterhout, 2014).

## How it fits together

```
   atlas (you)      supervisor        other managers
        \                |                /
         \  claims       |               /
          v              v              v
       +-----------------------------------+
       |  atlas master   (leader)          |
       |  atlas master   atlas master      |   agree through Raft
       +-----------------------------------+
            |  start, stop       ^  what became of it
            v                    |
       atlas worker          atlas worker        one on every machine
            |                    |
          Docker               Docker
```

There is one program, `atlas`. These parts of it keep running, each as a process of its own and
usually on different machines:

| Part | What it does | How many |
|---|---|---|
| `atlas master` | Knows the state of the cluster and decides on claims | 1, or 3 so that one may fail |
| `atlas worker` | Starts and stops containers on its machine | One per machine |
| `atlas manager supervisor` | Keeps your services running | 1, or 2 so that one may fail |
| `atlas manager NAME` | Runs a [manager of your own](#your-own-managers) | As many as you like, or none |

All other commands, such as `atlas run`, do something and are done. You can use them from anywhere.

A **node** is a machine with a worker. A **task** is one container. A **service** is a number of
tasks that should always be running.

**Containers outlive Atlas.** Stopping or crashing any of these parts stops no container.

## Building

Needed: a C11 compiler, CMake 3.20 or later, Ninja, Git, and an internet connection the first time,
to fetch the libraries.

```
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build
```

The build also checks the code, with whichever of Python, clang-format, cppcheck, clang and jscpd are
installed. Add `-DATLAS_CHECKS=OFF` to the first command to leave that out.

The result is `build/atlas`. There is no installer: copy it to a directory on your `PATH`.

## Trying it on one machine

Docker has to be running, and you must be allowed to use it. Without certificates Atlas talks to
this machine only, so nothing is exposed.

```
atlas dev
```

This runs a master, a worker and a supervisor until you press Ctrl+C. In another terminal:

```
atlas run --name hello --port 8080:80/local nginx:1.29
atlas tasks
curl http://127.0.0.1:8080
atlas stop cli/hello
```

The first command starts one nginx web server in a container:

| Part | Meaning |
|---|---|
| `atlas run` | Start one container now |
| `--name hello` | Call it `hello`. Atlas lists it as `cli/hello`; `cli` means that a person started it |
| `--port 8080:80/local` | Port 8080 on the machine leads to port 80 in the container, where nginx listens. `/local` means that other machines cannot reach it |
| `nginx:1.29` | The Docker image to run: nginx, version 1.29. Docker downloads it if it is not there yet |

Nothing says on which machine, so Atlas picks the one with the most free memory that has room;
`atlas tasks` shows which. Nothing sets limits either, so it gets the defaults: 0.1 CPU and 64 MB of
memory.

The command returns once the container is running, and the container stays up until you stop it. If
it crashes, **Atlas does not start it again**: `atlas run` is for one-off things. What has to stay
up is a [service](#running-services).

Options of `atlas dev` go to the worker, for instance `atlas dev --volume data=/srv/data`. The state is kept in
`atlas.journal`, in the directory where you started it.

## Setting up a cluster

In this example the masters are 10.0.0.1, 10.0.0.2 and 10.0.0.3. Workers and people connect to the
masters, on port 7400; workers need no open port for Atlas.

### 1. The cluster

Do this once, on your own computer:

```
atlas init prod alice
atlas connect 10.0.0.1:7400 prod
```

The first makes the cluster `prod`: the folder `ca-prod`, with the key that makes all other
certificates, and your own certificate, in the folder `alice-prod`. **Keep `ca-prod` to yourself**:
whoever has it can do anything in the cluster. The second says where its first master will be, and
makes `prod` the current cluster: every `atlas` command on this page works on it from now on. It
sends nothing, so no master needs to run yet: the commands that need the cluster check it.

Atlas remembers this in `.atlas`, in your home directory, with a copy of your certificate, so that
moving `alice-prod` breaks nothing. Each command that reaches a master of the cluster learns from it
where all of its masters are. For more than one cluster, see [docs/setup.md](docs/setup.md#several-clusters):
`atlas connect staging` switches to another. Scripts can use `--master` and `--tls`, or
`ATLAS_MASTER` and `ATLAS_TLS`, instead. Naming a master there means that nothing in the file
counts.

### 2. The masters

Still on your own computer:

```
atlas master --create-config m1 --new-cluster
```

This starts nothing. It makes the folder `m1`, with everything the server needs, for the address that
`atlas connect` was given:

| File | |
|---|---|
| `config.json` | Its settings |
| `ca.pem`, `cert.pem`, `key.pem` | Its certificate |
| `atlas-master.service` | Only for [starting after a reboot](#5-after-a-restart-of-the-server) |

Copy that folder and the `atlas` program to the server 10.0.0.1, and start it there:

```
atlas master m1
```

`--new-cluster` makes `m1` start the cluster. That counts only the first time: `m1` keeps in its
`cluster.json` which cluster it belongs to, and never starts another one, not even when it loses its
journal.

Make the other masters the same way, without `--new-cluster`: `atlas master --create-config m2`.
Copy the folder, and start it with `atlas master m2`. It asks the masters to let it join, and the
others reach it at the address it connects from; give `--address` when that is not where they reach
it, as behind NAT. Each gets a vote once it has caught up; `atlas masters` shows it.

### 3. The workers

For every machine that is to run containers:

```
atlas worker --create-config node-1
```

It knows where the masters are from `atlas connect`. Copy the folder `node-1` to the server, with
the program, and start it there:

```
atlas worker node-1
```

To offer a file or directory of that server to services, put it in `config.json`, under a name:

```json
"volumes": { "app-data": "/srv/app/storage" }
```

`"cpu": 2` or `"memory": "4g"` offer less than the whole machine. `atlas worker --help` lists the
other options; in the file they are written without the dashes.

### 4. The supervisor

```
atlas manager supervisor --create-config services
```

Copy the folder to two servers, and start it on both. One works, the other takes over if it
disappears:

```
atlas manager supervisor services
```

### 5. After a restart of the server

What you start this way stops with the terminal. To let Linux start a worker whenever the server
starts, put everything in its place, and switch it on:

```
sudo cp atlas /usr/local/bin/
sudo mkdir -p /etc/atlas
sudo cp -r node-1 /etc/atlas/worker
sudo systemctl enable --now /etc/atlas/worker/atlas-worker.service
```

For a master or supervisor, replace `worker`. On a system without systemd, let something else keep
`atlas worker /etc/atlas/worker` running.

| To | Do |
|---|---|
| Change a setting | Edit `/etc/atlas/worker/config.json`, then `sudo systemctl restart atlas-worker` |
| Upgrade Atlas | [One command](#upgrading-atlas) on your own computer, for all servers |
| Read the log | `journalctl -u atlas-worker` |
| Stop it for good | `sudo systemctl disable --now atlas-worker` |

Containers keep running throughout.

## Running services

Describe them all in one file, say `services.json`. Comments are allowed:

```jsonc
{
  "services": {
    "web": {
      "image":  "nginx:1.29",
      "count":  2,                           // how many copies; default 1
      "cpu":    0.5,                         // default 0.1
      "memory": "256m",                      // default 64m
      "env":    { "MODE": "production" },
      "ports":  ["8080:80/local"],           // local: only this machine can reach it
      "mounts": ["app-data:/data:ro"],       // a volume that some machine offers; ro: read-only
      "stop_timeout": 30,                    // seconds to stop in; default 10
      "health": "curl -fs http://localhost/" // a command that succeeds if a copy works
    }
  }
}
```

```
atlas deploy services.json    # run these services, and wait until they do
atlas status                  # see how they are doing
atlas logs web                # see what the copies of one have written
```

**Health checks.** Without one, Atlas only knows that a container runs. With `health`, it runs that
command inside the container every ten seconds. A copy for which it fails three times in a row is
replaced, and an update goes on only once the new copy is healthy. The program has to be in the
image: many have no `curl`. A copy that starts slowly, or should be checked more often, can say so:
`"health": { "command": "...", "every": 5, "grace": 120 }`; see
[docs/services.md](docs/services.md#health-checks).

`atlas deploy` tells what happens, and ends with an exit code of 0 once everything runs well. If
something is stuck for ten seconds, for instance because an image does not exist, it says why and
ends with 1; the supervisor keeps trying. With `--no-wait` it does not wait.

The cluster stores the description; the file itself is no longer needed.

- **The file is complete.** A service that is not in it is stopped.
- **Change it and deploy again.** Copies are replaced one at a time, each only after the last one
  has run for five seconds. If the new version will not start, the other copies are left alone.
- **There are never too many copies.** A new one starts only after the old one has ended, so a
  service with a single copy is briefly away.
- **You do not say where a service runs.** It runs where there is room and where its volumes are. If
  there is no such place it waits, and `atlas status` says why.

[docs/services.md](docs/services.md) has the details.

### Private images

Images that take a login, such as your own on GitHub, need one more thing: the login. Add it to
`.atlas/config.json` in your home directory, where Atlas also remembers your cluster:

```json
"registries": {
  "ghcr.io": { "username": "alice", "password": "..." }
}
```

Then run `atlas deploy` as usual. It gives the login to the cluster, and from then on every machine
can use it, also those that you add later. One of your machines tries it first; if it does not work,
nothing is deployed.

- **Docker Hub** is called `docker.io`.
- **Use a token** that can only download images, instead of your real password. GitHub, GitLab and
  Docker Hub all have those.
- **To remove a login**, put `"ghcr.io": false` there, and deploy.
- **A colleague** who deploys does not need the login too.

The masters keep it encrypted, and it is never shown.
[docs/security.md](docs/security.md#logins-for-registries) has the details.

### One-off tasks

For instance a database migration, before a deploy:

```
atlas run --wait --mount app-data:/data my-app:1.2 ./migrate.sh
```

With `--wait` the command lasts as long as the task and returns its exit code. What you start with
`atlas run` is not restarted when it ends. Run `atlas` by itself for all options.

### Names

Containers can find a service by its name, wherever it runs:

```jsonc
"db":  { "image": "postgres:17", "ports": ["5432:5432"] },
"web": { "image": "my-app", "env": { "DATABASE_URL": "postgres://db.services.atlas:5432/app" } }
```

This takes a manager for names, on two machines whose addresses stay the same. Make a folder for
each, copy it there, and start it:

```
atlas manager names --create-config names-1 10.0.0.1 --forward 1.1.1.1
atlas manager names --create-config names-2 10.0.0.2 --forward 1.1.1.1
```

`--forward` is the DNS server that knows all other names. Then add this to the `config.json` of every
worker, and restart it. It counts for containers that are started after that:

```json
"dns": ["10.0.0.1", "10.0.0.2"]
```

**From then on these containers depend on it for every name**, also those on the internet. That is why
there should be two. [docs/names.md](docs/names.md) says what happens if one fails.

## The web page

You can also see and change the services in a browser. Set a password first, on your own computer:

```
atlas password
```

Then open `https://SERVER:7480`, where `SERVER` is the server that the supervisor runs on. The
browser warns about the certificate once; let it go on. With `atlas dev` it is
`http://127.0.0.1:7480`.

Everyone who can reach that server can reach the page, but it is of no use without the password. If
you do not want a page, put `"web": false` in the supervisor's `config.json`.

If services were changed on the page, `atlas deploy` does not undo that by accident: it shows what
differs, and stops. `atlas services > services.json` gets the latest, and `atlas deploy --replace`
goes ahead. [docs/web.md](docs/web.md) has the details.

## Your own managers

Not everything is a service that should always be running. A *manager* of your own decides what runs,
for work that is different. It is a program in any language: it reads lines of JSON that say what
there is in the cluster, and prints lines of JSON that say what it wants.

[examples/batch.py](examples/batch.py) is one that runs jobs, each of them once. Give it a list of
jobs, `jobs.json`:

```json
[
  { "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.1, "memory": 16777216 },
  { "id": "job-2", "image": "busybox", "args": ["sleep", "5"], "cpu": 0.1, "memory": 16777216 }
]
```

With `atlas dev` running in another terminal:

```
atlas manager batch -- python3 examples/batch.py jobs.json results.txt
```

It finds a machine for each job, and ends when all are done. How they ended is in `results.txt`.

- **Atlas does the rest**: certificates, finding the master that leads, and connecting again when
  the connection is lost.
- **It has the same rights as the supervisor**, and can run anywhere: on your laptop or on a server.
- **If it stops, its tasks keep running.** When it starts again it hears what became of them.

`atlas manager --create-config batch -- python3 batch.py jobs.json results.txt` makes a folder to copy
to a server, as for the other parts. `atlas managers` shows the managers. When one is gone for good,
`atlas managers remove batch` stops its tasks and forgets it.

[docs/managers.md](docs/managers.md) explains how to write one.

## Daily operation

| To | Do |
|---|---|
| See the machines and their volumes | `atlas nodes` |
| See how the services are doing | `atlas status` |
| See what runs | `atlas tasks`, or with `--all` also what has ended |
| See and change the services in a browser | `atlas password`, then [the web page](#the-web-page) |
| See the masters, and which one leads | `atlas masters` |
| See the managers, and what they use | `atlas managers` |
| Remove a manager that is gone, and stop its tasks | `atlas managers remove NAME` |
| Use private images | [Add the login](#private-images) and deploy |
| Read the output of a service or task | `atlas logs NAME` |
| Stop a task | `atlas stop OWNER/ID`. One of a service is started again |
| Stop a service | Remove it from the file and deploy |
| Add a machine | `atlas worker --create-config NAME`, copy the folder, start it |
| Forget a machine that is gone | `atlas nodes remove NAME`, once its worker is not connected: its tasks are lost, and are replaced. See [setup.md](docs/setup.md#removing) |
| Change what a machine offers | Restart its worker with other options; its tasks keep running |
| Upgrade Atlas on all servers | `atlas upgrade FILE` |
| Replace a master | Start the new one without a journal; one that is gone for good: `atlas masters remove m2` |
| Block a certificate that was lost or stolen | `atlas cert block NAME`, see [security.md](docs/security.md#blocking-certificates) |

In `atlas tasks` a task is shown as `OWNER/ID`; for a task `services/web.1a2b3c4d.5e6f7a8b` the
container is `atlas-services-T-web.1a2b3c4d.5e6f7a8b`. A container that has ended is kept for ten
minutes, so that its output can still be read.

**Logs.** Every part writes to its standard error. Under systemd: `journalctl -u atlas-worker`.

**Backups.** Keep a copy of the masters' journals (not of `atlas.journal.key`), the services file and the CA's folder, such as `ca-prod`. Atlas
does not copy what is in volumes.

**Certificates** last five years; Atlas warns during the last thirty days.

### Upgrading Atlas

On your own computer, where `atlas init` made the CA:

```
atlas upgrade ./atlas-new
```

`atlas-new` is the new program. Atlas sends it to all servers and replaces itself there, one server
at a time. Containers keep running. If the new program does not work on a server, that server goes
back to the old one within a minute, and the upgrade stops there.

A server that is switched off is upgraded when it is back. `atlas upgrade` without a file shows
which version every server has. It signs the program with the CA of the current cluster, so run it
where `atlas init` made that.

[docs/upgrade.md](docs/upgrade.md) has the details.

## When something fails

| What | What happens |
|---|---|
| A container ends | Its service starts another. If it keeps failing, less and less often, up to once a minute |
| A machine | After a minute its tasks count as lost, and services start them elsewhere |
| A worker | Its containers keep running; a restarted worker takes them over |
| Docker does not answer | The worker changes nothing and keeps trying |
| The leading master | Another takes over within seconds, if most masters are left |
| Most masters | Nothing can be started or replaced, but all that runs keeps running |
| `atlas manager supervisor` | What runs keeps running; a spare one takes over |
| A manager of your own | What it started keeps running; when it returns it hears what became of it |

Two things to know:

- **A machine that is lost may still be running its containers**, if it was only the network that
  failed. Until it is back they can overlap with their replacements.
- **If most masters are lost for good**, you start over with a new one. The containers go on.

### If most masters are lost

This is for when they never come back. If they are only away, wait.

1. **Switch off every old master, or make sure that it cannot reach the other machines.** Also those
   that still work. Atlas cannot check this for you, and two clusters would fight over your machines.
2. Start a first master in the same way as ever, at the address of one of the old ones, with an empty
   journal:

   ```
   atlas master m1 --leave
   atlas master m1 --new-cluster
   ```

   This takes the folder `m1` that you made for it. `--leave` makes it forget the cluster that it
   belonged to, which it keeps in `cluster.json`: otherwise it would wait to be added back to that.
   If you do not have the folder any more, make it again with `atlas master --create-config m1
   --new-cluster`, where `atlas init` made the CA; without that there is no way back.
3. The workers refuse it, as it is a new cluster. On each machine, stop the worker, and start it again
   after:

   ```
   atlas worker /etc/atlas/worker --leave
   ```

   Do the same for every manager that has a folder with settings.
4. Wait until `atlas nodes` shows all machines. That takes about a minute: the master waits for them, so
   that nothing is started twice. A machine that comes later is no problem for services, but a job
   that ran on it may have been started again.
5. Repeat what the old masters knew: `atlas deploy`, `atlas password`, the logins for registries, the
   secrets of your own managers. **Block certificates again that were blocked**: until then they work.
6. Add the other masters again, with empty journals.

Containers keep running all this time. [docs/worker.md](docs/worker.md#when-the-masters-have-lost-everything)
says how it works.

## What it does not do yet

- **Following output as it is written.** `atlas logs` shows what there is, and is done.
- **Updating without a gap**, by starting the new copy first.
- **Networks of its own.** Containers reach each other at [ports of the machines](#names), which is not
  encrypted. There is no load balancer.
- **Amazon's registry.** Its passwords work for twelve hours, so private images there take a new login
  for every download after that. Other [private images](#private-images) are no trouble.
- **Keeping secrets.** Environment variables can be read by every admin and are in the journals. Use
  a file in a volume.

Anyone who may run tasks has to be trusted with the machines. See
[docs/security.md](docs/security.md).

Managers have to be trusted as well: there is no limit to what one may use.

## More

[docs/](docs/README.md) explains how Atlas works inside, and why it was built that way.
`tools/e2e.sh build` tests everything with real containers, in about 25 minutes.
`tools/test-setup.sh` tests setting up a server, and `tools/test-upgrade.sh` upgrading a cluster.
