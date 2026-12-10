# CLAUDE.md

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
