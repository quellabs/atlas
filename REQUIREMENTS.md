# What Atlas needs to run Quelize

Quelize is a PHP application. It will run on Atlas as two services:
`quelize-web`, and `quelize-cron` for its scheduled tasks. MySQL and the HTTPS
reverse proxy stay outside Atlas.

Everything it needs has been built. The documentation is in
[docs/services.md](docs/services.md) and [docs/worker.md](docs/worker.md).

## Example

The server offers its files by name:

```
atlas worker --volume quelize-data=/srv/quelize/storage \
             --volume quelize-database=/srv/quelize/database.local.php
```

The services ask for them by that name, in a file that `atlas deploy` hands to the
cluster:

```json
{
  "services": {
    "quelize-web": {
      "image": "quelize:03b4791",
      "cpu": 1,
      "memory": "512m",
      "ports": ["8080:80/local"],
      "mounts": [
        "quelize-data:/app/storage",
        "quelize-database:/app/config/database.local.php:ro"
      ]
    },
    "quelize-cron": {
      "image": "quelize:03b4791",
      "cpu": 1,
      "memory": "512m",
      "args": ["/app/deploy/cron-loop.sh"],
      "stop_timeout": 660,
      "mounts": [
        "quelize-data:/app/storage",
        "quelize-database:/app/config/database.local.php:ro"
      ]
    }
  }
}
```

A database migration is a task that one waits for; it ends with the task's exit
code:

```
atlas execute --docker-image=quelize:03b4791 --command=COMMAND \
    --mount=quelize-data:/app/storage \
    --mount=quelize-database:/app/config/database.local.php:ro
```

It gets 0.1 CPU and 64 MiB, which PHP's default `memory_limit` of 128M exceeds:
measure what the migration needs before relying on it.

## Requirements

### 1. Volumes

Both services share Quelize's `storage` directory, which holds uploads and the
key that decrypts saved database passwords. Configuration files with secrets are
mounted too.

- Data in a volume survives its container being replaced.
- Two services can mount the same volume.
- A container cannot write to a read-only mount.
- A task whose file or directory does not exist fails with a clear message. It
  is not created.
- `atlas execute` can mount volumes too.

### 2. Running where the data is

The data exists on one server only. Quelize asked to name that server, but a
service in Atlas says what it needs and not where it runs. It needs the volumes,
so it runs on a server that offers them. If that is down or full, the service
waits and the log says why.

### 3. Stop time per service

A billing run may take 10 minutes, and should not be killed halfway. The time is
stored with the task, so it applies to every stop: also when the service was
changed or removed from the file, when the supervisor has restarted, and when
someone uses `atlas stop`.

### 4. Ports for this server only

Docker publishes on all interfaces, which would expose Quelize without HTTPS. A
port with `/local` can only be reached from the server itself.

### 5. No overlap during updates

A replacement starts only once the copy it replaces has ended, even if that
takes its whole stop time. This needs no setting.

Not covered: a server that was declared lost may still be running the old copy.
Quelize's billing is safe in that case by itself.

## Left for Quelize to do

- A `Dockerfile`, and `deploy/cron-loop.sh`. The script must pass SIGTERM on,
  and end once its current run has.
- Its cron lock relies on process IDs, which mean nothing across containers.
- `storage` also holds caches, which have to be cleared when a new version is
  deployed.
- Inside a container 127.0.0.1 is the container itself, so MySQL on the server
  needs another address.

## Not needed yet

- Updating without a gap, by starting the new copy first. Atlas does not do
  that yet: see [docs/guide.md](docs/guide.md#what-it-does-not-do-yet).
