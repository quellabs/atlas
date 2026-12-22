# The cluster state

The masters know five things: **nodes**, **tasks**, the **epoch** of everyone who
has connected, **documents**: texts for managers, and **blocked certificates**. `src/core/cluster.c` holds them and the rules for changing them.

That code has no input or output, no clock and no randomness. Applying the same
changes in the same order always gives the same state. Everything else rests on
that: rebuilding the state at startup, and keeping masters identical.

## How the state changes

Nothing changes it directly:

1. The leader receives a message, say a claim.
2. It turns it into a **record** and hands that to Raft.
3. Once most masters have the record on disk, it is **committed**.
4. Every master applies it. The leader also tells whoever is concerned.

| Record | Meaning |
|---|---|
| `ADMIT` | Someone new connected, and needs an epoch |
| `NODE_UP` | A worker reported |
| `NODE_DOWN` | A worker disconnected |
| `NODE_LOST` | It stayed away too long |
| `NODE_REMOVE` | An admin says that a disconnected machine is gone: its tasks are lost, see [setup.md](setup.md#removing) |
| `ADOPT` | A worker has a task, and [the masters have lost everything](worker.md#when-the-masters-have-lost-everything); with the master whose proof it had |
| `NODE_UNVERIFIED` | After a recovery, a worker [cannot show where its containers come from](recovery.md#workers-that-cannot-show-where-they-come-from) |
| `TRUST` | An admin trusts such a node |
| `TASK_STATUS` | A worker says what became of a task |
| `CLAIM` | A manager wants to start tasks; or an admin one task, for `cli` (`atlas execute`) |
| `TASK_STOP` | A manager wants to stop one |
| `TASK_SEEN` | A manager knows how one has ended |
| `DOCUMENT` | An admin, or a manager itself, stores its text |
| `DOCUMENT_IF` | An admin stores a manager's text on the [web page](web.md#changing-a-service), only if the one there is still the one it was made from. The encrypted logins for registries and the accounts of the page are stored so too |
| `REMOVE` | An admin removes a [manager](managers.md#listing-and-removing-managers), its tasks and its texts |
| `BLOCK` | An admin [blocks certificates](security.md#blocking-certificates), or undoes that: what the admin signed, with their certificate |

A claim is decided when its record is *applied*, not when it arrives. So all masters
decide on it, against the same state, and come to the same answer.

Time is not in the state either. That a node has been away for too long is something
the leader notices; what it records is the conclusion.

## Nodes

```
 up  --- disconnected --->  down  --- a minute --->  lost
  ^                          |                        |
  +----------- the worker connects and reports --------+
```

While a node is **down** its tasks count as running: most of the time it is the
network that failed, or the worker being restarted. Once it is **lost** they are lost,
and managers replace them elsewhere.

## Tasks

```
 claimed --> starting --> running --> exited | failed | lost
```

| State | |
|---|---|
| claimed | Its resources are reserved |
| starting | The worker is pulling the image or creating the container |
| running | |
| exited | It ran and ended, with an exit code |
| failed | It never ran, for instance because there is no such image |
| lost | Its node was lost, or its container disappeared |

Tasks only move forward, and may skip steps. The last three states are final.

**A lost task stays lost**, even when its node returns with the container still
running: its manager may have replaced it. The returning node is told to stop it.

**A task is never restarted.** What replaces it is a new task, with a new ID.

That a task has been asked to stop is on record as well, and everyone who watches sees it. So
a manager that restarts knows which of its tasks are on their way out.

Ended tasks are kept for people to look at: the last 20 of each group, and 1000 in
all. But one whose node has not confirmed the end is always kept. That node may
still be running it, and must be told to stop when it returns.

So is **one whose manager does not know yet how it ended**. The manager was away, perhaps; when
it returns it finds out, however many have ended meanwhile. It then says `TASK_SEEN`, and the task
counts as one of those that are only there for people.

- Say it only once the result is safe, for instance written down. Saying it again does no harm.
- Whoever leaves 1000 ended tasks like this cannot claim any more, until it says so of some.
- Tasks of people (`atlas execute`, owner `cli`) are not kept like this, as nobody would say so.

## Claims

A claim lists placements ("this task on that node") and, if wanted, conditions ("none
of my tasks in group `web` are on that node"). It is all or nothing.

It is rejected if a node is unknown or not connected, if it does not have a volume that a
task mounts, if there is no room or a port is taken (which are told apart),
if a task ID is in use, if a condition does not hold, or if the manager has been
fenced.

Everyone who watches sees what each node has left, its ports included, and so can choose a place
where the claim will do. The check is still the master's: someone else may have been first.

**Atlas knows only the ports that it gave out itself.** If another program on the machine has a port,
a claim for it is accepted, and the task then fails when Docker starts it.

A manager that does not hear whether its claim was accepted can send it again: a
claim that was accepted before is accepted again, and nothing happens. Until the manager has said
that it has seen the task end, that is: after that the masters may have forgotten the task, and
would run it again.

## Documents

A document is a text of at most 512 KiB, with the ID of the manager it is for as its name.
That manager gets it after it connects, and whenever it changes; no other does. Storing it
again replaces it, and the last one counts.

The masters do not look inside. Only `atlas supervisor` knows what a service is, so a new kind of
manager needs no change to the masters. See [deploying](services.md#deploying).

The web page stores one only over the one it was made from: its record has the hash of that one,
and is applied only if it still matches, so of two changes made from the same document, the
second is refused. What a manager says of itself, its [status](managers.md#status), is not stored:
only the leader keeps it, in memory.

IDs and names that start with `atlas.` are reserved.

## Fencing

Two copies of one manager, each thinking it is the only one, would start everything
twice. So everyone who connects has an ID and an **epoch**, a number that goes up.

- A new instance asks for epoch 0, and gets the next one.
- One that merely reconnects shows the epoch it has.
- If that is no longer the last one, someone has taken over: it is refused, and stops.
- One that **stands by** does not ask for a new epoch while another with its ID is connected:
  it is told to come back later. If it is replaced itself, it stands by again.
- The epoch is checked again when a claim is applied, so a claim that was still under
  way when its sender was replaced does not count. Stopping a task goes the same way. Storing a
  document does not: that is a person's wish, made on the web page, and not the manager's.

This goes for workers as well: two workers with the same node name cannot both run.

Admins are the exception. They are people's tools, several can be connected at once, and
what they start belongs to the owner `cli`.

## On disk

Each master has a journal: a file of records that only grows. Each record has a checksum.

- **Written before acted on.** Records that arrive while others are being written share
  the next write.
- **A damaged end is cut off** when the master starts. That is normal after a crash: the
  last write was cut short, and nobody had been told that it succeeded. The original is
  kept in `FILE.damaged`.
- **It does not grow forever.** When it reaches 4 MiB it is replaced by a new one that
  starts with the state as it is now. That is written to `FILE.new`, which then replaces
  the old one in one step.
- **If writing fails, the master exits.** Carrying on would mean promising what it cannot
  keep.
