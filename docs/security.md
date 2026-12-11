# Security

## Every connection is mutual TLS

Both ends prove who they are. A cluster has its own **certificate authority** (CA),
which gives everyone a certificate with two things in it:

- a **role**: `master`, `worker`, `supervisor` or `admin` (the subject's `OU`)
- an **ID**: the name of the node, supervisor or master (the subject's `CN`)

| Who | May |
|---|---|
| `worker` | Connect as the node in its certificate, and report on that node's tasks |
| `supervisor` | Connect with the ID in its certificate, claim resources, stop its own tasks and read their output, and replace its own document |
| `admin` | Run tasks, stop any task, deploy services, read the output of any task, set the passwords of the web pages and the logins for registries, and add and remove masters |
| `master` | Be connected to, and take part in Raft |

Replacing the Atlas program on the servers takes the CA's key, which none of these have: see
[upgrade.md](upgrade.md#who-may-upgrade).

So a stolen worker certificate cannot be used to run anything, and only masters can
pose as one. This is checked twice: a certificate that is not a master's does not
allow being a TLS server at all, and the session looks at the role.

Only TLS 1.3 is used, with ECDSA P-256 keys. Session resumption is left out, and so
is everything in mbedTLS that Atlas does not need (`cmake/mbedtls_config.h`).

Host names are not checked: addresses change, and what matters is the role.

## The web page

Browsers have no certificate, so the supervisor's [web page](web.md) wants a password instead. It
uses TLS too, with a certificate that the supervisor has signed itself.

## Logins for registries

The [logins for private images](../README.md#private-images) go from `atlas deploy` to the masters,
who keep them as one of their documents. It is encrypted, with AES-256-GCM.

**The key** is in a file next to the journal, `atlas.journal.key`, which on Linux only its owner can
read. The leader makes it when it gets the first login, and gives it to the other masters over TLS,
before they get the login itself. So a copy of a journal is of no use without that file: do not put
the two in the same backup. If the key is lost, deploying again repairs it.

**Who gets a login.** Only a worker, for a task that the masters have given it, for the registry of
that task's image, and only when Docker does not have the image yet. The worker keeps it in memory
until Docker has it. Besides, one worker gets a new login to try it out. No message gives a login to
an admin or a supervisor.

**What this does not help against:**

- Someone who breaks into a master has both the key and the journal.
- Someone with a worker's machine or certificate can wait for a task with such an image.
- Once Docker has an image, every task on that machine can use it.
- Whoever may run tasks may run any image that the logins give access to.

So use a token that can only download images.

Encrypting logins for the workers, so that even the masters cannot read them, would need workers to
let new ones in on the secret. That is a lot for something that can only download images.

## Without certificates

Atlas then listens on, and connects to, this machine only (127.0.0.1 or ::1). Any
other address is refused, so that forgetting the certificates cannot expose a
cluster.

Anyone who can log in to that machine can then use the cluster. This is meant for
trying things out.

## Making certificates

```
atlas cert create ca                      # once; keep ca/ to yourself
atlas cert issue ca admin alice alice     # role, ID, directory to put it in
```

Masters, workers and supervisors get theirs from `--create-config`, which makes it with the rest of
their folder. `atlas cert issue` can make those too.

Each directory has `ca.pem`, `cert.pem` and `key.pem`. Copy it to the machine where
it is needed and pass it as `--tls DIR`, or set `ATLAS_TLS`.
People pass theirs to `atlas connect`, which keeps a copy, with the key, in `.atlas` in their home
directory. On Linux only they can read it.

A CA is valid for 20 years and a certificate for 5, unless you say otherwise.
Programs warn when they start with one that expires within 30 days. Existing files
are never replaced.

## What it does not do yet

- **Certificates cannot be revoked.** Someone with a stolen worker certificate can
  pose as that node until the CA is replaced. They cannot run tasks, but they can
  receive tasks meant for that node, *including the environment variables in them*.
- **On Windows, key files are not protected** beyond what their directory is. On
  Linux only their owner can read them.
- **Secrets are stored as they are.** Environment variables, in tasks and in what was
  deployed, are in the masters' journals and can be read by any admin. Secrets are better
  kept in a file that a [volume](worker.md#volumes) offers.
- **There are no separate permissions for admins.** An admin may do everything.
- **Tasks are not kept from the Docker host** beyond what Docker itself does. Whoever
  may run tasks has to be trusted with the nodes. They can only mount the volumes a node
  offers, but *every* task can mount those: there are no permissions per volume.
