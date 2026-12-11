# CLAUDE.md

## Backwards compatibility

**Never try to be backwards compatible.** Atlas is software in progress. When
something changes, change it everywhere and remove the old way: no aliases, no
old names that still work, no code or documentation for moving from an older
version, and no tests for that. Do not weigh it in a plan either.

The one exception is a rolling upgrade, so that a cluster never has to be stopped for a new version:
a program also understands the previous version of the protocol and of what the masters save. Those two
have separate versions, and must keep them: being able to talk with an older program does not mean
that it can read what is saved. How that works, and when an old version is dropped, is in
`docs/upgrade.md`.

## Proposing a plan

Before proposing how something should work:

1. **Start with the person using it.** Write down the shortest thing they could
   type or do to get the result, as if nothing had been built yet. Design back
   from that.
2. **Question every manual step.** For each thing the plan makes a person do,
   say why Atlas cannot do it. "It works that way now" is not a reason.
3. **Compare with a really different approach**, not a variation, and say in a
   sentence or two why the recommended one is better. If the simplest one for
   the user was rejected, say so and what it would cost.
4. **Say what was left out on purpose**, and what the user loses by that.
5. **Check it against the [architecture](#architecture).** If it conflicts with
   a rule there, explain the trade-off and get agreement before building it.

This is for designs and new features, not for small changes or fixes.

## Fixing the cause

Fix why a problem exists, not what it looks like. This holds for small fixes
too: a few lines can add a cost that stays for good.

1. **Find the cause.** Say why the current design allows the problem: what
   information, rule or ability is missing.
2. **Look for a change of the model** that makes the problem impossible, rather
   than one that notices it afterwards.
3. **Do not make the normal case pay for a rare one.** A recovery must not slow
   down a normal start, and a rare failure must not make everyone configure
   something. Say so whenever people who never meet the problem pay for it.
4. **Distrust workarounds**: extra timeouts, waiting, retries, special files,
   manual steps and copies of state. Each needs a reason why the design cannot
   do without it.
5. **One general mechanism beats several special cases.** If problems have the
   same cause, solve that once.
6. **Keep one source of truth.** Do not copy information because it is hard to
   reach where it is. Say which part owns it and how the others get it.
7. **Say how the solution itself fails**, and whether it adds a failure, or
   makes one worse.

When comparing approaches (see [above](#proposing-a-plan)), at least one must
attack the cause in another way, not be a variation of the same workaround.

If the real solution costs much more, say so honestly. A workaround can be the
right choice, but as a conscious compromise, not as the first idea.

## Architecture

Atlas makes a group of machines look like one large computer, on which
independent applications run. The idea comes from Apache Mesos, and the way
resources are claimed from Google's Omega. Atlas need not copy either, but
these rules keep what matters about them.

A **manager** is a program that decides what runs: it claims resources and
starts tasks with them. Mesos calls this a framework. The one that comes with
Atlas, for services, is the *supervisor*. The master is not a manager.

1. **The cluster is one pool of resources.** People do not have to think about
   machines. A manager sees the whole cluster: which machines there are, and
   what each has and has left of CPU, memory, ports and volumes. It may choose
   among them, as may a person who wants to. Otherwise a machine only matters
   where it sets a real limit, such as a local volume or a port.

2. **The master guards resources; managers decide what runs, and where.**
   The master holds the state of the cluster and checks every claim against it.
   It does not know what a manager does, and has no code for one in particular.
   It never gets a scheduler, not even a default one, that decides which manager
   gets resources. It may enforce limits that an admin sets. Workers run tasks,
   and decide nothing about the cluster either. Do not mix these roles for
   convenience.

3. **Managers claim, optimistically.** They all look at the same cluster and
   decide for themselves; the first valid claim wins. After a conflict they look
   again and retry. No resource offers, and nothing held back for one manager by
   default.

4. **Every manager is equal.** The supervisor has no privileges. Managers
   can be written in any language, against a stable, documented protocol, and
   without knowing Atlas's internals. Atlas may take TLS, finding the leader,
   epochs and reconnecting off their hands.

5. **Where a manager runs makes no difference.** On a laptop, on a server or
   inside the cluster, it has the same protocol and the same rights.

6. **Services are one kind of work among others.** Tasks that end, batch jobs
   and things nobody has thought of yet count just as much. Do not assume that a
   task should be restarted when it ends, or that every manager compares what
   should run with what does.

7. **A failure does not stop the work.** Containers keep running when any part
   of Atlas, or their manager, is gone. A manager that has crashed or is away is
   not one that was removed: only a person who removes it on purpose may end its
   tasks with it. An instance that has been replaced cannot change anything any
   more: its epoch is out of date.

8. **Keep it small.** One executable, with no database or coordination service
   next to it. Add an idea only when Atlas itself needs it, not because
   Kubernetes has it (Pods, Deployments, Operators) or because it may be useful
   one day. Take the simplest one that fits.

## File formats

**Never use YAML**, anywhere: not for configuration, not for examples, and no
dependency that needs it. Files that people write are JSON, in which Atlas also
accepts comments and trailing commas.

## Code style

Rules for all C code in `src/` and `include/`. The build checks the ones marked
*(checked)* with `tools/check-style.py` and clang-format before compiling
(`cmake/Checks.cmake`); a violation stops the build. The layout (rule 5) is
checked in `tests/` and `tools/` too.

1. **Always use curly braces** *(checked)*. Every `if`, `else`, `for`, `while`
   and `do` body is a `{ }` block, even when it is a single statement.

   ```c
   if (!node) {
       return NULL;
   }
   ```

   Not:

   ```c
   if (!node)
       return NULL;
   ```

2. **Opening braces go at the end of the line, never on a line of their own**
   *(checked)*. This includes function definitions: the `{` follows the
   parameter list. The same holds for `if`, `for`, `switch`, `struct` and every
   other block.

   ```c
   int at_task_final(int state) {
       ...
   }
   ```

   Not:

   ```c
   int at_task_final(int state)
   {
       ...
   }
   ```

3. **Every function has a docblock** *(checked)*, directly above its
   definition: a brief description of what the function does, then an
   `@param` line for every parameter and, if the function returns a value,
   an `@return` line. This holds for every function, `static` ones and
   `static inline` ones in headers included. The docblock lives at the
   definition only; a header's declarations carry no per-function comments
   (the header keeps a short overview of the module at the top). Functions
   that a macro defines are exempt.

   ```c
   /**
    * Finds a node.
    *
    * @param c   the cluster
    * @param id  its ID
    * @return    the node, or NULL
    */
   at_node *at_cluster_node(const at_cluster *c, const char *id) {
   ```

   A function without parameters or return value still gets a description:

   ```c
   /**
    * Prints the nodes.
    */
   static void print_nodes(void) {
   ```

4. **Functions fit on a screen**: about 35 lines at most, counting the
   docblock, the signature and the body. This is a rough guide, not a hard
   limit: a long `switch` or table that reads straight down may run over,
   but a function that does several things in a row should be split into
   helpers that each do one.

5. **Layout follows `.clang-format`** *(checked)*: 4-space indent, one blank
   line between functions, consecutive assignments and declarations aligned.
   **There is no limit on line length.** `tools/format.ps1` reformats the
   sources in place. clang-format does not add blank lines or comments inside
   functions: rules 6 and 7 are by hand.

6. **Code is written in paragraphs.** Inside a function, a blank line
   separates the steps: getting and checking the input, doing the work,
   handing back the result. Local variables go at the top of the paragraph
   that uses them. A function body is never one unbroken block of more
   than about 8 lines.

7. **Every paragraph that is not obvious gets a comment** saying *what* it
   does or *why*, not repeating *how* line by line. The comment sits on its
   own line(s) above the paragraph. Short trailing comments explain a single
   value or line (`/* bytes */`). Comments are full sentences in plain
   English; facts from outside name their source (the spec, Docker's API, the
   field).

   ```c
   int at_resume(at_conn *c) {
       if (c->state != OPEN) {
           return AT_ERR_NOT_OPEN;
       }

       /* The silence while we were not reading was our own doing. */
       c->paused  = 0;
       c->last_rx = uv_now(&c->net->loop);

       if (uv_read_start((uv_stream_t *)&c->tcp, on_alloc, on_read) != 0) {
           conn_close(c, AT_CLOSE_ERROR);
           return AT_ERR_IO;
       }
       return AT_OK;
   }
   ```
