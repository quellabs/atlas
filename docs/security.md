# Security

## Every connection is mutual TLS

Both ends prove who they are. A cluster has its own **certificate authority** (CA),
which gives everyone a certificate with two things in it:

- a **role**: `master`, `worker`, `manager`, `admin` or `lookup` (the subject's `OU`)
- an **ID**: the name of the node, manager or master, or `lookup` (the subject's `CN`)

| Who | May |
|---|---|
| `worker` | Connect as the node in its certificate, and report on that node's tasks. The first time it may also say [which tasks it has](worker.md#when-the-masters-have-lost-everything) |
| `manager` | Connect with the ID in its certificate, claim resources, stop its own tasks and read their output, replace its own document, and publish its own status |
| `admin` | Run a task (`atlas execute`, as `cli`), stop any task, deploy services, read the output of any task, set the logins for registries, manage the accounts of the [web page](web.md), add and remove masters, and block certificates |
| `master` | Be connected to, take part in Raft, and pass on to the leader what is asked on the masters' web page |
| `lookup` | Ask any master where a service can be reached, and where the masters are; nothing else. Every worker's folder has the same one, for its containers ([lookup.md](lookup.md#the-certificate)) |

Replacing the Atlas program on the servers takes the CA's key, which none of these have: see
[upgrade.md](upgrade.md#who-may-upgrade).

So a stolen worker certificate cannot be used to run anything, and only masters can
pose as one. This is checked twice: a certificate that is not a master's does not
allow being a TLS server at all, and the session looks at the role.

Nor can it make up tasks after a [recovery](recovery.md#what-a-task-record-proves): the leading master
signs every task that it sends to a worker with its own key, for that node, and a task is only taken
over with such a signature, from a master certificate that is valid now. Without one, the node waits
for an admin.

Only TLS 1.3 is used, with ECDSA P-256 keys. Session resumption is left out, and so
is everything in mbedTLS that Atlas does not need (`cmake/mbedtls_config.h`).

Host names are not checked: addresses change, and what matters is the role.

## The web page

The masters' [web page](web.md) takes no certificate: people log in with an account, a name and a
password, which admins add and remove with `atlas`. Every account may do everything on the page.
Stopping a task there is the same as `atlas stop`, with the same record; reading its logs the same
as `atlas logs`; changing a service is storing the supervisor's document, as `atlas deploy` does.
The admin certificate does not open the page, and an account does not work with `atlas`.

The page has its own port, apart from the manager API, and each master makes its own certificate
for it. A password is kept only scrambled, in the cluster's state; [web.md](web.md#how-it-is-kept-safe)
says how, and how wrong passwords are slowed down.

A master that does not lead [passes](web.md#any-master-will-do) what the page asks on to the
leader's manager API, over its own TLS connection, with the account in the header `Atlas-Account`.
The leader lets that header count only from a master that belongs to the cluster now, and checks
that the account is there. What it cannot check is the password: it takes the other master's word
for that. A master that someone has broken into can therefore stop tasks and change documents as
any account; it could already do much more, as it can be elected leader.

The supervisor plays no part in any of this, and has no rights for it: it publishes its status as
any manager may, and reads its document as any manager does. The masters never ask a manager for
anything on the page's behalf.

## Logins for registries

The [logins for private images](guide.md#private-images) go from `atlas deploy` to the masters,
who keep them as one of their documents. It is encrypted, with AES-256-GCM.

**The key** is in a file next to the journal, `atlas.journal.key`, which on Linux only its owner can
read. The leader makes it when it gets the first login, and gives it to the other masters over TLS,
before they get the login itself. So a copy of a journal is of no use without that file: do not put
the two in the same backup. If the key is lost, deploying again repairs it.
If two admins change the logins at the same moment, the second is refused and is told to try again.

**Who gets a login.** Only a worker, for a task that the masters have given it, for the registry of
that task's image, and only when Docker does not have the image yet. The worker keeps it in memory
until Docker has it. Besides, one worker gets a new login to try it out. No message gives a login to
an admin or a manager.

**What this does not help against:**

- Someone who breaks into a master has both the key and the journal.
- Someone with a worker's machine or certificate can wait for a task with such an image.
- Once Docker has an image, every task on that machine can use it.
- Whoever may run tasks may run any image that the logins give access to.

So use a token that can only download images.

**Amazon's key.** For Amazon's registry the masters keep an access key, in the same way, and ask
Amazon for a password with it: the leader, when a worker needs one. It asks over HTTPS, signed as
Amazon wants (Signature Version 4), and checks Amazon's certificate against the public CAs that the
machine trusts: on Windows its store of roots, on Linux the file that the system keeps them in.
The password is kept in memory only, for six hours, and a worker gets it as any other login.
Whoever breaks into a master has the key, which works until someone at Amazon disables it; the
passwords that workers get last twelve hours. So give the key no more than the right to download
images.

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
atlas init prod                   # once; keep ca-prod/ to yourself
atlas cluster prod --master 10.0.0.1:7400
atlas admin --create alice
```

`atlas init` makes the CA of the cluster `prod`, in `ca-prod`. The name of the cluster is in the CA's
certificate, so every certificate that it makes is of that cluster, and every part takes the name
from there. `atlas admin --create alice` makes a certificate for the admin `alice`, in `alice-prod`,
with the CA of the current cluster; `atlas admin --create bob` makes one for another admin. It never
replaces anything. See [setup.md](setup.md).

Masters, workers and managers get theirs from `--create-config`, which makes it with the rest of
their folder, with the CA of the current cluster.

Each directory has `ca.pem`, `cert.pem` and `key.pem`. Copy it to the machine where
it is needed; the part's `config.json` names it as `"tls"`, relative to its own folder.
`atlas admin --create` keeps a copy of the first admin's certificate, with the key, in `.atlas/clusters/NAME` in
their home directory; an admin whose certificate was made on another computer passes theirs to
`atlas admin --use`, which does the same. On Linux only they can read it. The CA's key is never copied:
the commands that need it, `--create-config` and `atlas upgrade`, look for it where `atlas init`
made it.

A CA is valid for 20 years and a certificate for 5, unless you say otherwise.
Programs warn when they start with one that expires within 30 days. Existing files
are never replaced.

## Blocking certificates

When one has been lost or stolen:

```
atlas cert block node-1       # every certificate made for node-1 until now
atlas cert blocked            # which are blocked; with --all everything that was ever done
atlas cert unblock node-1     # it was a mistake
```

A new certificate for the same ID works at once, so make that one after the block. Blocking a worker
shuts out the real one as well. Its containers keep running, but after a minute its node counts as
lost, and managers start its tasks elsewhere: give it its new certificate quickly.

Any admin may block any certificate. Someone who blocks their own ID keeps the certificate that they
are using. If *that* is the stolen one, make a new one first, and block the old one with it.

What was done with a certificate before that is not undone. A blocked manager's tasks go on, for
instance, until somebody stops them.

**How it works.** The `atlas` command signs the block with your own key, and sends your certificate
with it. The leader checks it before it records it: your certificate is an admin's, valid now and not
blocked, and your clock differs from the leader's by less than an hour. It does not change what you
signed. A block is a [record](state.md#how-the-state-changes), so it counts once most masters have
it, and survives like everything else. It holds the ID and a time: what was made up to then is
blocked. That time never goes back, not even when it is unblocked and blocked again: the leader refuses
a block whose time is earlier than the last one, which only happens when your clock is behind.

The masters send every worker the blocks, the last one for each ID, and workers keep them. They use
them to refuse a blocked master, and to bring them to a [recovery](recovery.md#blocks) when all masters
are lost. So that a worker can always send them, the leader refuses a block once they would take more
than 512 KiB.

Every master checks the certificate of whoever connects, before anything else, and that of every master
that it connects to. When a block is committed, each of them also ends the connections that it has already.
A master that is cut off does not know of it, but cannot do harm: it only sends people on to the
leader, and one that cannot reach most masters is not the leader.

**A master** can be blocked when there are enough without it, and it does not lead. It then gets no
more records or keys, and its vote does not count. If it will not come back, also remove it:
`atlas remove master`.

A worker that has the block refuses that master too: it takes nothing from it, and tries the others.
Only blocks that an admin has signed count, so nobody else can make a worker refuse a master. A worker
that was away when the block was undone refuses the master until it sees that: from another leader, or
from this one if it leads, as the undoing is signed by an admin as well. That does not work if the admin
who signed it has been blocked since, or if their clock was behind that of the one who made the block. Then
give the master a new certificate.

**Who did what** is on record: for each block, the ID in the admin's certificate, when that
certificate was made, and the time, all signed by the admin. Of the last 4096 only those that still
count are sure to be kept.

Clocks matter a bit: the time of a block is that of the admin's computer, which may differ an hour
from the leader's. It should not differ from that of the computer that makes certificates, which
usually is the same one.

**After a recovery** an unblock counts only if the certificate that signed it is still valid. A
signature does not show when it was made: someone with the key of an admin whose certificate has
expired could otherwise make up an unblock and date it back. A block counts also from an expired
certificate, as it can only shut out more. So a legitimate unblock can be lost: Alice blocks a
certificate, later unblocks it, her certificate expires, and then all masters are lost. After the
recovery the ID is blocked again. Any admin can unblock it again, and a certificate for that ID that is
made after the block works anyway. See [recovery](recovery.md#after-a-recovery).

## What it does not do yet

- **Only masters and workers check which certificates are [blocked](#blocking-certificates).** Managers
  and people do not. So whoever has a stolen certificate of a *master*, and can also change where the
  network leads to, can pose as a master to them, and to a worker that has not received the block: a new
  one, one that was away, or one that was connected to them already. Only a new CA helps against that.
- **On Windows, key files are not protected** beyond what their directory is. On
  Linux only their owner can read them.
- **Secrets are stored as they are.** Environment variables, in tasks and in what was
  deployed, are in the masters' journals and can be read by any admin. Secrets are better
  kept in a file that a [volume](worker.md#volumes) offers: see [the guide](guide.md#secrets).
- **There are no separate permissions for admins.** An admin may do everything.
- **Tasks are not kept from the Docker host** beyond what Docker itself does. Whoever
  may run tasks has to be trusted with the nodes. They can only mount the volumes a node
  offers, but *every* task can mount those: there are no permissions per volume.
