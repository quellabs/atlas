# The cluster state

The masters know three things: **nodes**, **tasks**, and the **epoch** of everyone who
has connected. `src/core/cluster.c` holds them and the rules for changing them.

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
| `NODE_UP` | An agent reported |
| `NODE_DOWN` | An agent disconnected |
| `NODE_LOST` | It stayed away too long |
| `TASK_STATUS` | An agent says what became of a task |
| `CLAIM` | A scheduler wants to start tasks |
| `TASK_STOP` | A scheduler wants to stop one |

A claim is decided when its record is *applied*, not when it arrives. So all masters
decide on it, against the same state, and come to the same answer.

Time is not in the state either. That a node has been away for too long is something
the leader notices; what it records is the conclusion.

## Nodes

```
 up  --- disconnected --->  down  --- a minute --->  lost
  ^                          |                        |
  +----------- the agent connects and reports --------+
```

While a node is **down** its tasks count as running: most of the time it is the
network that failed, or the agent being restarted. Once it is **lost** they are lost,
and schedulers replace them elsewhere.

## Tasks

```
 claimed --> starting --> running --> exited | failed | lost
```

| State | |
|---|---|
| claimed | Its resources are reserved |
| starting | The agent is pulling the image or creating the container |
| running | |
| exited | It ran and ended, with an exit code |
| failed | It never ran, for instance because there is no such image |
| lost | Its node was lost, or its container disappeared |

Tasks only move forward, and may skip steps. The last three states are final.

**A lost task stays lost**, even when its node returns with the container still
running: its scheduler may have replaced it. The returning node is told to stop it.

**A task is never restarted.** What replaces it is a new task, with a new ID.

Ended tasks are kept for people to look at: the last 20 of each group, and 1000 in
all. But one whose node has not confirmed the end is always kept. That node may
still be running it, and must be told to stop when it returns.

## Claims

A claim lists placements ("this task on that node") and, if wanted, conditions ("none
of my tasks in group `web` are on that node"). It is all or nothing.

It is rejected if a node is unknown or not connected, if resources or a port are taken,
if a task ID is in use, if a condition does not hold, or if the scheduler has been
fenced.

A scheduler that does not hear whether its claim was accepted can send it again: a
claim that was accepted before is accepted again, and nothing happens.

## Fencing

Two copies of one scheduler, each thinking it is the only one, would start everything
twice. So everyone who connects has an ID and an **epoch**, a number that goes up.

- A new instance asks for epoch 0, and gets the next one.
- One that merely reconnects shows the epoch it has.
- If that is no longer the last one, someone has taken over: it is refused, and stops.
- The epoch is checked again when a claim is applied, so a claim that was still under
  way when its sender was replaced does not count.

This goes for agents as well: two agents with the same node name cannot both run.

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
