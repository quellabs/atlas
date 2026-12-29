# Using Atlas

How to install a cluster, run services on it, and look after it. How it works inside is in the
[other documents](README.md).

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
atlas master
atlas worker app
atlas supervisor
```

Each keeps running, so use three terminals, or let Linux
[start them at boot](#5-after-a-restart-of-the-server). Without a folder, a part runs on this server
only, with its defaults; the master creates a new, empty cluster the first time. The worker's
settings are in the folder `app`, in `config.json`. Here they offer a directory of this server to
containers:

```json
{ "volumes": { "app-data": "/srv/app/storage" } }
```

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
| `atlas supervisor` | Keeps your services running | 1, or 2 so that one may fail |
| A [manager of your own](#your-own-managers) | Decides what runs, for other work | As many as you like, or none |

All other commands, such as `atlas execute`, do something and are done. You can use them from anywhere.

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
atlas execute \
  --image=ubuntu:latest \
  --command="sleep 3600"
```

This starts one container:

| Part | Meaning |
|---|---|
| `atlas execute` | Run one container now, once |
| `--image=ubuntu:latest` | The image to run. It is downloaded if the machine does not have it yet |
| `--command="sleep 3600"` | What to run in it, by `/bin/sh -c`, so the shell's quoting and `;` work. Without it, the image's own command runs |

It says what becomes of the task, such as `cli/x-4f0c2a9b1d3e5f67 on node-1: running`. Atlas named it:
`cli` means that a person started it, and `x-` and a random number make it new. It picks the machine
with the most free memory that has room, and gives the task 0.1 CPU and 64 MB of memory. With
[`--mount`](#one-off-tasks) it picks one that offers the volumes as well.

The command waits until the task has ended, and exits with its exit code. The task does not depend
on it: press Ctrl+C, and the task goes on. In another terminal:

```
atlas tasks
atlas logs cli/x-4f0c2a9b1d3e5f67
atlas stop cli/x-4f0c2a9b1d3e5f67
```

**Atlas does not start it again** when it ends: `atlas execute` is for one-off things. What has to
stay up, or needs ports or more memory, is a [service](#running-services).

`atlas dev --volume data=/srv/data` offers a directory to containers. The state is kept in
`atlas.journal`, in the directory where you started it, and the worker's settings in the folder
`atlas-dev-worker` there.

## Setting up a cluster

In this example the masters are 10.0.0.1, 10.0.0.2 and 10.0.0.3. Workers and people connect to the
masters, on port 7400; workers need no open port for Atlas.

### 1. The cluster

Do this once, on your own computer:

```
atlas init prod
atlas cluster prod --master 10.0.0.1:7400
atlas admin --create alice
```

The first makes the cluster `prod`: the folder `ca-prod`, with the key that makes all other
certificates. **Keep `ca-prod` to yourself**: whoever has it can do anything in the cluster. The
second says where its first master will be, and makes `prod` the current cluster: every `atlas`
command on this page works on it from now on. It sends nothing, so no master needs to run yet: the
commands that need the cluster check it. The third makes your own certificate, in the folder
`alice-prod`.

Atlas remembers this in `.atlas`, in your home directory, with a copy of your certificate, so that
moving `alice-prod` breaks nothing. Each command that reaches a master of the cluster learns from it
where all of its masters are. For more than one cluster, see [setup.md](setup.md#several-clusters):
`atlas cluster staging` switches to another.

### 2. The masters

Still on your own computer:

```
atlas master --create-config m1 --new-cluster
```

This starts nothing. It makes the folder `m1`, with everything the server needs, for the address that
`atlas cluster` was given:

| File | |
|---|---|
| `config.json` | Its settings |
| `ca.pem`, `cert.pem`, `key.pem` | Its certificate |
| `atlas-master.service` | Only for [starting after a reboot](#5-after-a-restart-of-the-server) |

Copy that folder and the `atlas` program to the server 10.0.0.1, and start it there:

```
atlas master m1
```

`--new-cluster` makes `m1` start the cluster: its `config.json` says `"new_cluster": true`. That
counts only the first time: `m1` keeps in its `cluster.json` which cluster it belongs to, and never
starts another one, not even when it loses its journal. If `atlas cluster` was given no master yet, fill in `"address"` in `m1/config.json` first: where the others reach it.

Make the other masters the same way, without `--new-cluster`: `atlas master --create-config m2`.
Copy the folder, and start it with `atlas master m2`. It asks the first master, which its `"master"` names, to let it join, and the
others reach it at the address it connects from; set `"address"` in its `config.json` when that is
not where they reach it, as behind NAT. Each gets a vote once it has caught up; `atlas masters` shows it.

### 3. The workers

For every machine that is to run containers:

```
atlas worker --create-config node-1
```

It knows where the masters are from `atlas cluster`. It offers the whole machine. Copy the folder
`node-1` to the server, with the program, and start it there:

```
atlas worker node-1
```

Its settings are in `node-1/config.json`. Those that keep their default are there too, commented out,
with what they are for. To offer a file or directory of that server to services, put it in under a
name:

```jsonc
"volumes": { "app-data": "/srv/app/storage" },
```

`"cpu": 2` or `"memory": "4g"` offer less than the whole machine.

### 4. The supervisor

```
atlas supervisor --create-config services
```

Copy the folder to two servers, and start it on both. One works, the other takes over if it
disappears:

```
atlas supervisor services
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
[services.md](services.md#health-checks).

`atlas deploy` tells what happens, and ends with an exit code of 0 once everything runs well. If
something is stuck for ten seconds, for instance because an image does not exist, it says why and
ends with 1; the supervisor keeps trying. With `--no-wait` it does not wait.

The cluster stores the description; the file itself is no longer needed.

- **The file is complete.** A service that is not in it is stopped.
- **Change it and deploy again.** Copies are replaced one at a time, each only after the last one
  has run for five seconds. If the new version will not start, the other copies are left alone.
- **There are never too many copies.** A new one starts only after the old one has ended, so a
  service with a single copy is briefly away.
- **It runs where there is room** and where its volumes are. If there is no such place it waits, and
  `atlas status` says why. A service can also be kept to particular machines, or spread over
  racks, with `"constraints"`, such as `[["disk", "IS", "ssd"], ["rack", "UNIQUE"]]`, by the
  attributes that the workers' settings give them ([services.md](services.md#constraints)).

**Reaching a service from another one.** Containers use the network of their server: a service's
port is a port of the machine it runs on, which the master gives to one task only. Traffic between
services goes over the servers' network as the programs send it, so use TLS in the programs where it
needs protecting. A program can ask the masters where a service runs:
`GET /api/v1/lookup/db` answers the addresses and ports of its copies. The container mounts
`atlas.lookup`, which has the certificate for it; [lookup.md](lookup.md) shows how. A program that
cannot ask needs the address itself: keep the service to one machine and give the others that
machine's address, which `atlas nodes` shows, and the port: `"constraints": [["node", "IS", "storage-1"]]` for the
database, and `"DATABASE_URL": "postgres://10.0.0.5:5432/app"` in the service that uses it. A service
whose volume only one machine offers stays there already. If that machine's address changes, change
the file and deploy again.

[services.md](services.md) has the details.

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
- **Google, Azure and Amazon** each have a login of their own, which can be in the same list:

```json
"registries": {
  "europe-docker.pkg.dev": { "google": "key.json" },
  "myteam.azurecr.io": { "azure": { "client_id": "...", "client_secret": "..." } },
  "123456789012.dkr.ecr.eu-west-1.amazonaws.com": { "aws": { "access_key": "AKIA...", "secret_key": "..." } }
}
```

  - **Google:** the key file of a service account, as Google's console gives it. A path that is not
    absolute is in `.atlas`. `atlas deploy` reads it, and gives it as the password, with the
    username `_json_key`; other commands do not need it.
  - **Azure:** a service principal: its application (client) ID and its secret. They are the
    username and the password.
  - **Amazon:** an access key. Amazon has no password that lasts: the masters ask Amazon for one
    with the key whenever a machine needs it, and keep it for six hours; it works for twelve. Give
    the key only the right to download images. The masters must be able to reach Amazon's API,
    `ecr.REGION.amazonaws.com`. A deploy that gives them a key has them ask Amazon first: a key
    that Amazon refuses is not stored.
- **To remove a login**, put `"ghcr.io": false` there, and deploy.
- **A colleague** who deploys does not need the login too.

The masters keep it encrypted, and it is never shown.
[security.md](security.md#logins-for-registries) has the details.

### Secrets

A password in `env` can be read by every admin, and is in the masters' journals. Keep it in a file on the
machine instead, and offer that file as a [volume](worker.md#volumes): the masters then only know the volume's name.
For example, the password of a database.

**1. Make the file**, on every machine that may run the service:

```
sudo mkdir -p /etc/atlas/secrets
sudo install -m 600 /dev/null /etc/atlas/secrets/db-password
sudo nano /etc/atlas/secrets/db-password
```

Only root can read it now. That is enough for images whose program starts as root, as that of Postgres does. If the
program runs as another user, give the file to the number of that user: `sudo chown 1000 ...`.

**2. Offer it**, in the `config.json` of the worker there, and restart the worker. Its containers keep running:

```jsonc
"volumes": { "db-data": "/srv/db", "db-password": "/etc/atlas/secrets/db-password" },
```

**3. Use it**, in `services.json`. Many images read a password from a file if you say which:

```json
{
  "services": {
    "db": {
      "image": "postgres:17",
      "memory": "512m",
      "env": { "POSTGRES_PASSWORD_FILE": "/run/secrets/db-password" },
      "mounts": ["db-data:/var/lib/postgresql/data", "db-password:/run/secrets/db-password:ro"]
    }
  }
}
```

The service only goes to machines that offer the volume. A program that takes its password only from the environment
can get it from the file as it starts, if its image has a shell and no entrypoint of its own:

```jsonc
"args": ["sh", "-c", "DB_PASSWORD=$(cat /run/secrets/db-password) exec ./my-app"]
```

**To change a secret**, replace the file on every machine, and then the copies of the service: a container that runs
may keep seeing the old file. Press **Restart** on the [web page](#the-web-page), or put another text in the service's
`"restarted"`, such as the date, and deploy. (Postgres uses this file only to create a new database; after that,
change the password in Postgres itself.)

**What this does not do:** whoever may run tasks can mount the volume, and so read the secret. The file is not
encrypted, and Atlas does not copy it to other machines.

### One-off tasks

For instance a database migration, before a deploy, with the [volumes](worker.md#volumes) that the
application uses:

```
atlas execute --image=my-app:1.2 --command="./migrate.sh" \
    --mount=app-data:/app/storage --mount=app-config:/app/config/database.php:ro
```

`--mount` takes `VOLUME:PATH`, as `mounts` in a [service](services.md) does, with `:ro` to only read
it; give it once for every volume. The task runs on a machine that offers them all. If none that is
connected does, the command says why, such as which volume none of them offers, and starts nothing.

The command lasts as long as the task and returns its exit code. What you start with
`atlas execute` is not restarted when it ends. It has 0.1 CPU and 64 MB, and no ports: a task that
needs those, or more memory, is run by a [manager](managers.md).

## The web page

You can also see the cluster in a browser, and change the services there. Every master serves the
page at its `web` setting: with `atlas dev` that is `http://127.0.0.1:7402`. With certificates you
log in with an account, which an admin adds:

```
atlas account add alice
```

Set `web` to an address the browser can reach, such as `"0.0.0.0:7402"`, and open
`https://10.0.0.2:7402`. The browser warns about the master's certificate, which the master made
itself; [web.md](web.md#opening-it) says how to trust it.

The page shows the overall machine, its nodes, every service with its copies and every other task,
and the managers. A service can be changed, restarted and removed there, and each task's logs read
and the task stopped. A change waits while the supervisor is away, and the page says so.

If services were changed on the page, `atlas deploy` does not undo that by accident: it shows what
differs, and stops. `atlas services > services.json` gets the latest, and `atlas deploy --replace`
goes ahead; if that removes services, such as one added on the page, `--prune` is needed as well.

## Your own managers

Not everything is a service that should always be running. A *manager* of your own decides what runs,
for work that is different. It is a program in any language, that talks to a master's API over HTTP:
it is told what there is in the cluster, and asks for what it wants.

[examples/batch.py](../examples/batch.py) is one that runs jobs, each of them once. Give it a list of
jobs, `jobs.json`:

```json
[
  { "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.1, "memory": 16777216 },
  { "id": "job-2", "image": "busybox", "args": ["sleep", "5"], "cpu": 0.1, "memory": 16777216 }
]
```

With `atlas dev` running in another terminal, give it a folder whose `config.json` says its ID:

```
mkdir batch && echo '{"id": "batch"}' > batch/config.json
python3 examples/batch.py batch jobs.json results.txt
```

It finds a machine for each job, and ends when all are done. How they ended is in `results.txt`.

- **It has the same rights as the supervisor**, and can run anywhere: on your laptop or on a server.
  It finds the master that leads, and connects again when the connection is lost, by itself.
- **If it stops, its tasks keep running.** When it starts again it hears what became of them.

For a real cluster, `atlas manager --create-config batch` makes its folder: a certificate, and a
`config.json` with its ID and the master it reaches, which you change to the API of one of yours. You start the manager
yourself, however you like. `atlas managers` shows the managers. When one is gone for good,
`atlas remove manager batch` stops its tasks and forgets it.

[managers.md](managers.md) explains how to write one.

## Daily operation

| To | Do |
|---|---|
| See the whole cluster: CPUs and memory used and free, running tasks, nodes up | `atlas pool` |
| See the machines and their volumes | `atlas nodes` |
| See how the services are doing | `atlas status` |
| See what runs | `atlas tasks`, or with `--all` also what has ended |
| See the cluster in a browser, change services, and stop any task | [The web page](#the-web-page) |
| Let someone log in to the web page | `atlas account add NAME` |
| See the masters, and which one leads | `atlas masters` |
| See the managers, and what they use | `atlas managers` |
| Remove a manager that is gone, and stop its tasks | `atlas remove manager NAME` |
| Use private images | [Add the login](#private-images) and deploy |
| Read the output of a service or task | `atlas logs NAME` |
| Stop a task | `atlas stop OWNER/ID`. One of a service is started again |
| Stop a service | Remove it from the file and deploy |
| Add a machine | `atlas worker --create-config NAME`, copy the folder, start it |
| Forget a machine that is gone | `atlas remove node NAME`, once its worker is not connected: its tasks are lost, and are replaced. See [setup.md](setup.md#removing) |
| Change what a machine offers | Restart its worker with other options; its tasks keep running |
| Upgrade Atlas on all servers | `atlas upgrade FILE` |
| Replace a master | Start the new one without a journal; one that is gone for good: `atlas remove master m2` |
| Block a certificate that was lost or stolen | `atlas cert block NAME`, see [security.md](security.md#blocking-certificates) |

In `atlas tasks` a task is shown as `OWNER/ID`; for a task `services/web.1a2b3c4d.5e6f7a8b` the
container is `atlas-prod-services-T-web.1a2b3c4d.5e6f7a8b`. A container that has ended is kept for ten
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

This covers the masters, the workers and the supervisors. A manager of your own
is not upgraded: you do that yourself, when you choose. It keeps working with old and new masters.

A server that is switched off is upgraded when it is back. `atlas upgrade` without a file shows
which version every server has. It signs the program with the CA of the current cluster, so run it
where `atlas init` made that.

[upgrade.md](upgrade.md) has the details.

## When something fails

| What | What happens |
|---|---|
| A container ends | Its service starts another. If it keeps failing, less and less often, up to once a minute |
| A machine | After a minute its tasks count as lost, and services start them elsewhere |
| A worker | Its containers keep running; a restarted worker takes them over |
| Docker does not answer | The worker changes nothing and keeps trying |
| The leading master | Another takes over within seconds, if most masters are left |
| Most masters | Nothing can be started or replaced, but all that runs keeps running |
| `atlas supervisor` | What runs keeps running; a spare one takes over |
| A manager of your own | What it started keeps running; when it returns it hears what became of it |

Two things to know:

- **A machine that is lost may still be running its containers**, if it was only the network that
  failed. Until it is back they can overlap with their replacements.
- **If most masters are lost for good**, `atlas recover` makes a new master lead what is left. The containers go on.

### If most masters are lost

This is for when they never come back. If they are only away, wait. `atlas recover` makes a new
master lead the machines and containers that are left: see [recovery.md](recovery.md).

## What it does not do yet

- **Following output as it is written.** `atlas logs` shows what there is, and is done.
- **Updating without a gap**, by starting the new copy first.
- **Keeping secrets.** Environment variables can be read by every admin and are in the journals. Use
  [a file in a volume](#secrets).

Anyone who may run tasks has to be trusted with the machines. See
[security.md](security.md).

Managers have to be trusted as well: there is no limit to what one may use.
