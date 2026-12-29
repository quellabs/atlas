# Recovery

If most masters are lost for good, the cluster cannot decide anything any more. Recovery makes one
master lead again, as a new **instance** of the same cluster. The containers keep running all the time.

```
atlas master m1                        # on the server: with an empty journal, or that of a master that survived
atlas recover --master 10.0.0.5:7400   # on your computer, where atlas init made the CA; m1's address
```

```
Workers that reached it:
  node-1               instance 5f3a9c01e2d4b876, generation 1   4 containers
  node-2               instance 5f3a9c01e2d4b876, generation 1   2 containers
Workers that reached it but cannot show where they come from:
  node-3               no instance                            3 containers
10.0.0.5:7400 has no journal, so it cannot tell which machines did not report.

Workers that cannot show where they come from are not trusted: their containers are
not taken over, and while one of them runs, their nodes do not count as up.

Every machine not listed above must be switched off, or unable to reach the old masters.
So must the old masters themselves. Atlas cannot check either. Is that so? yes
10.0.0.5:7400 leads instance 9b0e44d7a1c3f205 of cluster prod, generation 2.
Claims are refused until you press Enter. Machines that report now:
  node-1 up, 4 tasks
  node-2 up, 2 tasks
```

`atlas recover` takes the master's address with `--master`, as the `atlas` command knows no names of masters. With
`--yes` it does not ask. Closing its input instead of pressing Enter leaves the cluster recovering:
`atlas recover --done` ends that later, through any master of the current cluster.

## What you deployed

Every master keeps the whole journal, and one that joins gets it from the leader. So start m1 with the
journal of a master that survived, if there is one: then it keeps everything, and the masters that are
added later get it from m1.

Only if no journal survived is what was deployed gone, and the logins for registries with it. The
workers cannot bring them back: they know what runs, not what should, and they never see logins. What
runs goes on: the supervisor changes nothing until it has been told what should run. Deploy your file
again. Copies whose service is the same go on running, and `atlas deploy` hands the cluster the logins
that your settings have.

So your file is the copy of what you deployed. Keep it, and after a change on the
[web page](web.md#the-page-and-servicesjson), save it again with `atlas services > FILE`.

**Deploy the whole file, and the current one.** After a recovery without a journal nothing is deployed,
so `atlas deploy` has nothing to compare the file with: it does not stop a file that would undo a
change on the page, or remove services, as it does otherwise. A service that is not in the file is
stopped, and a copy whose service differs is replaced.

## Identity and instance

A cluster has an **identity**: its CA and its name. It never changes. Another CA is another cluster,
which TLS already refuses.

A cluster has an **instance**: a random 64-bit number. The master made with `--new-cluster` makes the first one, which
has **generation** 0. Each recovery makes a new instance, with the next generation. Raft's cluster number
is the instance number, so masters of different instances do not talk to each other, as now.

Recovery needs the CA's key, and nobody else can make an instance that follows another: not a master,
not an admin. So a master can never declare itself the successor.

## The recovery statement

`atlas recover` signs this with the CA's key:

| Field | |
|---|---|
| `kind` | The text `atlas recovery 1`, so that the signature cannot count for anything else |
| `cluster` | The cluster's name |
| `generation` | 1 or higher |
| `instance` | The new instance |
| `previous` | The instance that it follows, of generation - 1 |
| `blocks` | The hash of the block history that this recovery starts from; see [blocks](#after-a-recovery) |
| `made` | When it was signed. Only for people: nothing is ordered by it |

These are encoded as every message is (`src/net/msg.c`), then hashed with SHA-256 and signed with
ECDSA P-256, as an [upgrade](upgrade.md#who-may-upgrade) is. The signature follows the fields.

The **chain** of an instance is its statements, from generation 1 up to its own. An instance of
generation 0 has none. The masters keep the chain in their journal, and every snapshot has it.

## What workers and managers keep

A worker keeps `cluster.json` in its folder:

| Key | |
|---|---|
| `instance`, `generation` | The instance it belongs to |
| `chain` | The statements of that instance |
| `from` | After a recovery: the instance it came from, until the master has taken over its tasks |
| `blocks` | See [blocks](#blocks) |
| `masters` | The masters of its instance, as they last told it: see [setup.md](setup.md#finding-the-masters) |

A worker started without a folder keeps it in the current directory, as `atlas dev` keeps its journal.
The file is written as a new file, flushed to disk, renamed over the old one, and then the directory is
flushed too (on Windows, where that cannot be done, the rename is made durable with a flag). Only then
does the worker go on. Otherwise a power cut could undo what the protocol relies on.

The supervisor
uses the masters' API, and keep only `instance` and `generation`: see
[managers that use the API](#managers-that-use-the-api). A manager of one's own gets the same in
`subscribed`, and should keep it too; nothing forces it. The `atlas` command keeps the same file for each
cluster in its settings, and does as a worker does: it follows an instance that was recovered from its
own by itself, and refuses a master of an instance that does not follow it. Only to move it to another
cluster does it need `atlas cluster NAME --leave`: see [setup.md](setup.md).

## Accepting a master

`HELLO` says which instance and generation the worker has, and `from`; `WELCOME` gives the master's
instance and its chain. The worker then decides:

| The worker has | The master has | |
|---|---|---|
| Nothing | Anything | Accept it, and keep it |
| Instance N | Instance N, with the same chain | Accept it |
| Instance N, generation g | A chain that leads from N to its own instance | Accept it, and keep the new chain |
| Anything else | | Refuse it |

The same instance with another chain, or another generation, is refused: one of the two is damaged or
made up, and nothing shows which.

A chain leads from N if, among its statements of a generation above g, the one of g + 1 has `previous`
N, each next one has the instance of the one before as `previous`, every generation follows the one
before, every signature is valid, every `cluster` is this one, and the last `instance` is the master's.
So a worker that missed several recoveries follows them all at once.

Refusing means: the worker logs why, and tries the other masters it knows, as after a lost connection.
It does not stop, as the right master may come back. A master of the old instance is refused this way
by every worker that has joined the new one: it cannot make a statement.

A new cluster, made with `--new-cluster`, has generation 0 and no chain. A worker that already has an instance
refuses it. That also catches a master whose folder was made with `--new-cluster` again by accident.

### Managers that use the API

A manager that subscribes through the API is told, in `subscribed`, the master's `instance`, its
`generation`, and its `history`: the instance of each generation, from 0 to this one, so that the last
is the instance itself. The masters checked the statements that make that history; the manager trusts
it, as it trusts the master that its certificate shows to be one. It decides:

| The manager has | The master has | |
|---|---|---|
| Nothing | A history of `generation` + 1 instances that ends with its own | Accept it, and keep it |
| Instance N, generation g | Instance N, generation g or higher | Accept it |
| Instance N, generation g | Instance N, a lower generation | Refuse it |
| Instance N, generation g | Another instance, of a higher generation, whose history has N at g | Accept it, and keep it |
| Anything else | | Refuse it |

A higher generation alone is not enough: the history has to show that the master's instance was made
from the manager's own, by recoveries. A history that does not hold together is refused as well.

Refusing means: the manager logs why, and tries again at the address in its settings. It does not
stop. To let it join another instance, remove `cluster.json` from its folder while it is stopped, or
run it with `--leave`. A manager without a folder keeps the instance only while it runs.

### Moving a worker to another cluster

```
atlas worker FOLDER --leave
```

Run it while the worker is stopped, and start it again after. This removes the instance, the chain,
`from` and the masters from `cluster.json`: everything the worker knows of its cluster. It keeps the blocks. They are signed, so they count wherever the CA is the same,
and a master of another CA drops them. Its containers keep running, but no master takes them over
without an admin's word any more: see
[workers that cannot show where they come from](#workers-that-cannot-show-where-they-come-from). So only
do this once you have decided what happens to them. A new folder from `--create-config` has no history
and no blocks. The same holds for managers, which have no containers.

This is also the only way for a worker on another chain to join. It refuses every master of this
instance, and logs which instance it belongs to and this command. Nothing a master or an admin sends
over the network changes that: the chain is checked as always. Someone who can run commands on the
machine has to decide.

## Forks

Two statements of the same generation, following the same instance, can only exist if someone with the
CA's key signed both: for instance by running `atlas recover` on two servers. Then there are two
instances, A and B, and **the cluster is split in two**. Each worker follows the one it reaches first,
and refuses the other, and all that follow it. A worker that joined A has no way to know that B exists.

Nothing in the protocol resolves this; following the first one seen only keeps each worker consistent.
A person has to: decide which instance goes on, switch off the masters of the other, and move its
workers over with `--leave`, after deciding what happens to their containers.

A later recovery notices a fork if it reaches workers of both sides: see below. It cannot notice one
whose other side it does not reach.

## Before the statement: who is there

`atlas recover` must know which instance it follows. No master knows that any more, so the workers
say it. A master that has no journal, and asks to join a cluster as `atlas master m1` then does, also
listens to workers. Each tells its node, its instance, its chain, its blocks, and how many containers it
has. The master checks the chains and the blocks, and keeps the list in memory. It tells the worker to try again later.

What a worker says here only decides which instance to follow. The number of containers is for people
to read. It decides nothing about which tasks are taken over, or whether a node is up: only what is
committed later does.

Workers only reach m1 if it has the address of one of the old masters: that is what their configuration
lists. A server with a new address works only after the address is added to every worker.

`atlas recover --master` with m1's address asks m1 for that list, and goes on only if:

- At least one worker has an instance, or m1 has a journal.
- All instances that workers have, and m1's if it has a journal, lie on **one** chain. A worker that
  missed a recovery is on it too, further back. The instance to follow is the newest of them.
- If m1 has a journal, its instance is that newest one. A journal of an older instance is a master
  that was left behind: it would bring back what was undone since.

Two instances that are not on one chain are a fork, even if they share the statements up to a point.
Then the command shows what each worker said, and stops. It does not guess which history counts.
Workers that are still at the instance where the two sides parted belong to both, and decide nothing.

The command shows three groups:

1. **Workers that reported an instance on the chain.** Their containers will be taken over.
2. **Workers that reported no instance.** These will not be trusted; see
   [below](#workers-that-cannot-show-where-they-come-from). Workers on another chain make it a fork, and
   the command stops, as said above.
3. **Machines that did not report.** With a journal, m1 knows the nodes in it and lists them. Without
   one, it cannot know which machines there were. Then this group is "every machine not listed above".

You then confirm that **every machine of the third group, and every old master, is switched off or
cannot reach the old masters**. Your answer establishes only that you believe so. It does not show
that every worker reported, that the third group is off, or that it cannot reach the old masters. A
machine of the third group that still runs and reaches an old master goes on in the old instance.

The command also shows the block history that it puts together from what the workers and m1's journal
brought (see [blocks](#after-a-recovery)): how many records, and which IDs are blocked.

The command then makes a new instance number, and signs the statement, with the hash of that block
history. It sends m1 the statement and the history itself. m1 checks the signature, that the statement
follows the instance that the list showed, and that the history has the hash in the statement. So m1
uses exactly the history that you saw, also if more workers reached it meanwhile. It starts:

- With a journal, it keeps its state, but is the only master, with the new instance as its Raft cluster
  number.
- Without one, it starts an empty state.

Either way the first record is `RECOVERY`, with the whole chain and the block history. The master
writes its new journal in one go: the state it has as a snapshot, its new list of masters, and
`RECOVERY` as the first entry after it, in a new term. A crash leaves the old journal or the new one,
never half of it. It leads only once `RECOVERY` is applied, so it welcomes no worker before that. From then on the
instance is **recovering**. A master that has a `RECOVERY` refuses another statement for the same
generation: if m1 crashed after writing it, running `atlas recover` again finds it recovering.

## While recovering

1. A worker connects. Its `HELLO` says its instance, and `from` if it has one.
2. The worker checks the chain, and keeps the new instance, with its old one as `from`. From now on it
   refuses the old masters, even if it crashes before step 5.
3. The master may take over its tasks only if `from`, or the instance in `HELLO`, is in the chain
   before the current one. Otherwise see [below](#workers-that-cannot-show-where-they-come-from).
4. The master asks it for its tasks. A worker that has just started answers once Docker has told it
   whether each container it found still runs. It sends a `TASK_RECORD` for every Atlas container that
   Docker has on that machine, running or ended, also one whose end the old masters had already on
   record, as they may have lost that. Then it reports again, with the state of each: for an ended one,
   its exit code, from Docker. A container that is gone has no record, as nothing is left of it. One
   that has not started yet is stopped instead: its label does not say all of the task, so no master
   could start it.
5. The master records every task that it does not know as taken over (`ADOPT`), and then the node as up
   (`NODE_UP`). Both are committed in that order, and managers hear of them in that order. So a node is
   never up for a manager before all its tasks are there. Once `NODE_UP` is applied, the master tells
   the worker `JOINED`, and the worker removes `from`.
6. Every **claim** is refused, with the reason `recovering`, also those of `atlas execute`. The master
   forgets a refused claim: it is not a queue. A manager claims again once it hears `done`. Stopping a
   task is allowed, as is everything else.
7. You press Enter in `atlas recover`, or later run `atlas recover --done`. The master records
   `RECOVERED`. Whether a claim is refused is decided when it is applied, against the state: so no claim
   is accepted before `RECOVERED` is committed.

A worker that comes later, even after `done`, goes through the same steps: its tasks are recorded before
its node is up.

If a worker crashes during these steps, it comes back with `from`, and the master asks again. If the
master crashes, or another master takes over, the journal has `RECOVERY` and no `RECOVERED`: the instance
is still recovering, and the next leader goes on where it was, with the same instance and generation.
Running `atlas recover` again against a master that is recovering does not sign anything: it shows how
far it is, and lets you say that you are done. Only when no master of the new instance is left at all
does a new recovery make the next generation, following this one.

Nothing else waits. A cluster made with `--new-cluster` never waits for anything, and takes over nothing.

## Workers that cannot show where they come from

A worker that has no instance, because it never had one, its `cluster.json` was lost, or it left with
`--leave`, proves nothing about where its containers come from. Nor does one that runs a program of the
version before this design. (A worker on another chain does not get this far: it refuses the master.)
The same holds for a single container whose task record cannot be proved; see
[what a task record proves](#what-a-task-record-proves). Taking them over would
let anyone with a worker's certificate make up tasks. But if its node simply counted as up, managers
would see their tasks there as absent, and start them again while the originals run.

So in an instance that was recovered (generation 1 or higher), a node that has never been up in this
instance, and whose worker cannot show where it comes from, becomes **unverified** if it has any Atlas
containers that run:

- The containers that it cannot show are not taken over. Those with a valid proof are.
- It is not up: managers see it as `unverified`, and its tasks as unknown, never as absent. Nothing can be
  placed there. `atlas status` says that a service with a copy there is stuck until a person decides,
  so `atlas deploy` does not wait for it.
- An admin decides: `atlas nodes trust NODE`, or the machine is switched off and removed with
  `atlas remove node NODE`, or its containers are removed and it is re-enrolled with `--leave`.
- It stays unverified when its worker disconnects: it is never declared lost, so its tasks are not.

`atlas nodes trust NODE` first shows every container that the worker reports, with its owner and task,
and how many do not say which task they are (those stay as they are, and run on unmanaged),
and says what trusting means: **these containers become tasks of this cluster, because you say so.**
Nothing shows that they belong to its history. A worker from another chain may bring tasks of a forked
cluster; one whose `cluster.json` was lost has lost exactly what would have fenced it off from its old
instance. So first make sure that the other side is not active any more, and that these containers may
run here. After you confirm (or with `--yes`), the master records that you trust it (`TRUST`, with your name),
and takes over its containers as in step 4, without the proof of the next section: your word takes its
place. Every other check is made, and a task that is known already is not taken over. Then the node is up.
Its worker must be connected, as only it says what it has. What is taken over is what it reports when
you confirm, which may differ from what was shown if containers ended in between.

A node without any Atlas containers that run is up as usual. That is a choice about what a worker's certificate
is trusted with, and it is the same as now: a worker is trusted to say **what Docker has on its own
machine**: which containers, whether they run, how they ended. It can already say that a task there
has exited, which makes its manager act on it. What it is not trusted with is **which task of which
manager** a container is, as that would let it make up tasks of any manager. A worker that reports no
containers says only the first. Someone with a stolen worker certificate who lies about that can do the
same harm today, by reporting the tasks there as ended. Treating every such worker as unverified would
make every machine that is added to a recovered cluster wait for an admin, for no protection that the
rest of the protocol has.

A node that was up in this instance before is trusted as usual, also during an upgrade with a
worker of the version before. In a cluster of generation 0 nothing changes: containers that the masters
do not know are left alone, as now.

## What a task record proves

A worker's certificate proves which machine it is, not which manager a container belongs to. So the
record carries proof of that from a master: when the leader sends `TASK_START`, it signs the task with
the key of its own master certificate. The worker stores that signature, and the certificate, in the
container's labels with the description.

What is signed, in the same way as the recovery statement:

| Field | |
|---|---|
| `kind` | The text `atlas task 1` |
| `cluster` | The cluster's name |
| `instance` | The instance of the master that signed it |
| `node` | The node it was sent to |
| `task` | The description as the label has it: owner, ID, group, image, resources, ports, volumes; without arguments, environment and health check |
| `master` | The master's whole certificate |

The master checks every `TASK_RECORD` before it records `ADOPT`:

- It decodes, as every message must: a valid task description, valid IDs for the task and its owner.
- The certificate in `master` is signed by the CA, has the role `master`, is valid now, and is not
  blocked, by the blocks of the **recovery history**: those in `RECOVERY`, see [below](#the-boundary).
  Not by blocks that arrived later. The signature is valid for that certificate. A signature does not
  show when it was made, so a proof from a certificate that has expired is refused: its key could
  otherwise make up proofs. The tasks that such a master started wait for an admin, as below.
- `cluster` is this cluster, `instance` is in the chain at or before the current instance, and `node` is
  the reporting worker's, the ID in its certificate.
- No task with that owner and ID is known yet. If one is, on any node, the record changes nothing. If it
  is known on another node, the container is a second one with the same identity: after a fork, or made
  up. The task that is known keeps it, and the second container is stopped once its node is up, as a
  task found on the wrong node always is ([worker.md](worker.md)), with a warning.

A record that fails any of these is not taken over. If its container runs, its worker's node becomes
[unverified](#workers-that-cannot-show-where-they-come-from), so that its manager sees the task as
unknown rather than absent. So does a running container that sends no record: its label is missing,
or of a version before the proofs. Containers that have ended, or never started, do not make a node
unverified: nothing of them runs. Someone with a stolen worker certificate can then still say that a container
exists, but not make it a task of any manager: that takes a master's key. The leader signs when it sends,
not when the claim is applied: a signature differs each time, and the state of all masters must be the
same.

The state that follows in the report is what Docker says of the container: running, or ended with this
exit code. That is the same evidence that a worker gives for every task, recovered or not. It says how
the container ended, not that the job did what it should. A manager that needs to know that keeps its
own record of it, as the example manager for jobs does.

## What managers are told

On every start, before `ready`, a manager of a recovered instance is told its state, and again whenever
that changes:

```json
{"recovery": {"generation": 2, "state": "recovering"}}
```

`state` is `recovering` until you are done, then `done`, for good. An instance of generation 0 sends
nothing. A task that was taken over has `"taken_over": true`. A node can have the `status` `unverified`.

The master knows nothing of the tasks it did not take over. Only the manager knows what it had. So
the manager sorts its own tasks:

| | The manager had it on a node, and now | |
|---|---|---|
| **Known** | It is in the list | It is there, in the state shown |
| **Absent** | It is not in the list, and its node is up | Its node has no container for it |
| **Unknown** | It is not in the list, and its node is not up | Nobody knows yet |

**Absent never means that it succeeded.** It means that the container is gone: removed after it ended,
by hand, or with the machine. How it ended is not known. A manager that runs jobs must treat that as
"did not finish, as far as we know", and decide for itself whether running it again is safe.

A node is up only once all its tasks were taken over: see step 5. An unverified node is not up. An
unknown task can still become known later, even after `done`, if its machine returns.

**Unknown does not mean stopped.** Its machine may be cut off, with the container still running. A
manager that starts it again elsewhere may end up with two, until the machine reports and the first is
taken over.

The supervisor replaces what is absent or unknown once claims are accepted again, as it already replaces
a copy on a machine that was lost. So a service can briefly have a copy too many, which the supervisor
stops once it sees it. For most services that is better than having too few. For one where two copies at
once do harm, a service gets a setting:

```jsonc
"overlap": false   // replace a copy only once it is known to be gone; default true
```

Then the supervisor does not replace a copy on a machine that is away or lost, until the machine is up
again or removed. The same holds outside a recovery: it is the same risk. The supervisor keeps nothing of
its own, so after a recovery without a journal it cannot know of a copy on a machine that has not reported:
`atlas recover` had you confirm that every such machine is switched off or cut off.

The supervisor waits for `done` before it claims anything. The example manager for jobs,
[examples/batch.py](../examples/batch.py), keeps where it started each job: it waits for unknown ones,
and writes absent ones down without running them again, for a person to decide. These are the managers'
choices: the master only reports what it knows, and refuses claims while recovering.

## Blocks

An admin [blocks a certificate](security.md#blocking-certificates) without the CA, as now. What
changes is that the `atlas` command signs the block with the admin's own key:

| Field | |
|---|---|
| `kind` | The text `atlas block 1` |
| `cluster` | The cluster's name |
| `id` | The ID whose certificates are blocked, or unblocked |
| `action` | `block` or `unblock` |
| `until` | For `block`: every certificate for that ID whose start of validity (`notBefore`) is at or before this time is blocked. For `unblock`: 0 |
| `at` | When it was signed, by the admin's clock |
| `admin` | The hash of the admin's certificate, which is sent with it |

Encoded, hashed and signed as the statement, with the admin's key. The `atlas` command works out
`until`, also that an admin who blocks their own ID does not block the certificate in use. The leader
checks a block before it records it, and changes nothing in it: the certificate is an admin's, valid now
and not blocked; `at` and `until` are within an hour of its clock; `until` does not go back; a leader
cannot be blocked, and so on. Then it sends all connected workers the blocks: for each ID the last one,
with the certificates of who signed them, each once. A worker that connects gets them too. Workers keep
them in `cluster.json`, and replace them by what the masters send. The leader refuses a block once
they would take more than 512 KiB, so that a worker can always send them; nothing is ever cut off.

A worker sends its blocks only to a master that has said that no master leads, in its next `HELLO`.
Other connections do not carry them. That `HELLO` says that it brings them, also when the worker
keeps none, and only such a `HELLO` counts: until it arrives, the worker is not among those that
reached the master. So a recovery never looks complete while the blocks of a worker it lists are
still on their way.

The masters own the blocks, and decide what is blocked. A worker uses its copy for two things: to
bring it to a recovery, and to [refuse a master](security.md#blocking-certificates) whose certificate is
blocked.

It refuses such a master in a recovery too, and is then not among those that reached it. So recover with
a master whose certificate is not blocked, or give it a new one first. The worker's log says when it
refuses one.

### After a recovery

The block history of a recovery is put together during the census, from every worker that reported
there, and from m1's journal if it has one. It trusts nothing about them that it does not check itself:

1. The certificate in `admin` is signed by the CA, has the role `admin`, and was valid at `at`.
2. The record's signature is valid for that certificate.
3. `cluster` is this cluster.
4. An unblock only if that certificate is still valid now. A signature does not show when it was made,
   so an expired certificate's key could make up an unblock and date it back. A block counts also from
   an expired certificate: it can only shut out more. A legitimate unblock is then lost if its
   certificate expired before the recovery; any admin can unblock the ID again (see
   [security](security.md#blocking-certificates)).
5. `at` is at most an hour after now, and `until` at most an hour after `at`. A leader checks that when
   a block arrives; checking it again means that no record can block certificates that are made long
   after it, so whoever holds the CA can always make one that works.

It drops the others. Records with the same hash are one record. It does not matter which worker sent
them: a worker cannot make one up, it can only leave one out, and another worker brings it.

It then goes through them in the order of `at`, and of their hash where that is the same. A record
counts unless the admin who signed it was blocked at that point: the last record that counted for the
admin's ID is a `block` whose `until` is at or after the time the certificate in `admin` was made. For
each ID the last record that counts decides, and the history keeps only that one, in the same order. A
later block of an admin does not undo what that admin did before it. Workers that disagree, because one
missed a block that another has, give the same result in any order: all records go into one set first.

`atlas recover` shows how many valid records there were, and which IDs end up blocked. A history that
would take more than 512 KiB is not cut off: the recovery is refused.

This order is that of the admins' clocks, while the masters applied them in the order they arrived. If
the clocks differed, the outcome after a recovery can differ from the one before. Of the checks that
the leader made when a block arrived, only those in the list above are made again.

### The boundary

The history is final when the statement is signed: its hash is in the statement, and the history is in
`RECOVERY`. This is the **recovery history**. Everything that takes over tasks is checked against it,
and against nothing else:

- Every task record, from every worker, early or late, in any order, and after any crash of a master.
  So whether a task is taken over never depends on which worker connected first.
- The next leader, after a crash, reads the same history from the journal.

A worker that did not report in the census may still bring block records that the history does not
have: while it still comes from an instance before, it sends its blocks after `WELCOME`. Such a **late
record** is checked as above, and also against the blocks the masters have now: it counts only if it is
newer than the last one for its ID, and its admin is not blocked. Then it is recorded like a block that
an admin makes now: it applies to connections from then on, in the order it arrives, as every block does. It does not
change the recovery history, and so it does not change what was or will be taken over. A task signed by a
master certificate that a late record blocks is still taken over, before or after that record arrived:
whether its origin is valid is decided by the recovery history alone. But the master warns about it, in
its log and in `atlas tasks`, both for tasks that were taken over already and for those taken over later,
so that an admin can look at them and stop them.

The cost: a block that only late workers had does not protect task proofs. That matters only if someone
has both a master's key and a worker's certificate, and the block of that master was on no worker that
reported. The census shows how many workers reported; the more, the smaller that chance. Re-evaluating
earlier takeovers when a late record arrives was left out: a task that managers had seen as theirs could
then turn unknown again, at any time, depending on when a worker comes back.

After a recovery, the recovery history and the late records are what counts. From then on blocks are
applied in the order they arrive, as now.

## Order

Everything in a recovery happens in this order, and nothing depends on which worker or manager is first:

1. **Census.** Workers report, in memory only. A crash of m1 loses it; the workers report again.
2. **Statement.** You confirm what the census showed. The statement fixes the instance that it follows
   and the block history. A worker that reaches m1 after this changes neither.
3. **`RECOVERY`** is committed before m1 welcomes any worker or manager. Workers only see the new
   instance once it is durable, so no worker joins an instance that a crash could undo.
4. **Per worker:** it keeps the new instance and `from`, then sends its task records and report. The
   master records `TRUST` (if an admin gave it), then `ADOPT` for each task, then `NODE_UP`, then tells
   it `JOINED`. Each worker's tasks are checked on their own, against the recovery history, so workers
   can come in any order.
5. **`RECOVERED`.** Claims are refused until it is applied. Workers that come after it go through
   step 4 in the same way.

Three things still depend on order, on purpose:

- **Two workers with the same task.** The first whose `ADOPT` is committed has it; the other's container
  is stopped. That can only happen after a fork or with a made-up container, which both need a person
  anyway.
- **A worker that is newer than the census showed.** If the census missed every worker of a newer
  instance, the statement follows an older one. Those workers then refuse the new master, as their chain
  does not lead to it. That is a fork, and is handled as one.
- **Late block records** apply from when they arrive; see [the boundary](#the-boundary).

## Raft, certificates and versions

- **Raft** gets one operation, a restart: the master replaces its list of masters with only itself
  and the new cluster number, keeps what it applied as a snapshot, drops the entries after that, and
  adds `RECOVERY` in a new term, all in one write of its journal. Other masters are added later, with
  empty journals, as now.
- **Certificates** do not change. Recovery takes the CA's key; blocking takes an admin's.
- **The protocol** gets a new version: `HELLO` and `WELCOME` get the instance, `TASK_START` gets the
  master's signature, and there are new messages for the list of workers, the statement, `JOINED` and
  blocks. During an upgrade, a worker of
  the version before is accepted without any check, and keeps nothing. It cannot show where it comes
  from until it has the new program.
- **The state** gets a new version: `RECOVERY`, `RECOVERED`, the chain in snapshots, unverified nodes
  and signed blocks. A recovered master is the only one, so it writes the newest version at once.

## What this does not solve

- **Old masters that some machines can still reach.** If two of three old masters still run and reach
  each other, they still lead the old instance. Machines that never reached the new instance obey them,
  and what runs there may also run elsewhere. Nothing in a chain can show that they have stopped. That is
  why `atlas recover` asks, and why the answer must be true.
- **Two recoveries signed with the CA's key** split the cluster; see [forks](#forks).
- **Clock skew between admins.** Blocks are ordered by the clock of whoever signed them. If two admins
  block and unblock the same ID within the time that their clocks differ, the wrong one can win.
- **A block that only late workers had** does not protect task proofs; see [the boundary](#the-boundary).
- **A worker without an instance** accepts any master of its cluster. In a recovered instance its
  containers wait for an admin.
- **A manager that does not keep its instance**, if it speaks the protocol itself.
- **The first deploy after a recovery without a journal is not checked.** It removes and replaces
  without asking for `--prune` or `--replace`; see [what you deployed](#what-you-deployed).
- **A task whose container is gone** is absent, and how it ended is lost.

## Left out on purpose

- **Finding out by itself that the old masters are gone.** That cannot be done from a distance.
- **Recovering without the CA's key.** Then a stolen admin certificate could take over all workers.
- **Ending the wait by itself.** Atlas does not know how many machines there were.
- **Restoring a backup of the state.** The workers know what runs; an old backup does not.
- **Keeping secrets on workers.** They must not see them.
- **Resolving a fork.** Only a person can decide which side counts.
