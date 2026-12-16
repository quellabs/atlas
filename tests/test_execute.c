/* What atlas execute decides: its options, the task, where it runs, which
 * answers it tries again, and its exit status. */
#include "atlas/state.h"
#include "check.h"
#include "cli/commands/execution.h"
#include "core/util.h"

#include <stdio.h>
#include <string.h>

#define MB (1024ull * 1024)

/**
 * Reads arguments as atlas execute does.
 * @param o     set to the options
 * @param why   set to what is wrong
 * @param argc  number of arguments, with "execute"
 * @param argv  the arguments
 * @return      nonzero if they are valid
 */
static int parse(at_execution_options *o, char why[256], int argc, const char **argv) {
    return at_execution_parse(argc, (char **)(uintptr_t)argv, o, why, 256);
}

static void test_options(void) {
    at_execution_options o;
    char                 why[256];

    /* Both ways of giving a value. */
    const char *equals[] = { "execute", "--docker-image=ubuntu:latest", "--command=sleep 3600" };
    CHECK(parse(&o, why, 3, equals) && !strcmp(o.image, "ubuntu:latest") && !strcmp(o.command, "sleep 3600"));
    const char *spaces[] = { "execute", "--command", "echo 'a b'; exit 3", "--docker-image", "busybox" };
    CHECK(parse(&o, why, 5, spaces) && !strcmp(o.image, "busybox") && !strcmp(o.command, "echo 'a b'; exit 3"));
    const char *image[] = { "execute", "--docker-image=nginx" };
    CHECK(parse(&o, why, 2, image) && !o.command);

    /* Without an image there is nothing to run. */
    const char *none[] = { "execute", "--command=true" };
    CHECK(!parse(&o, why, 2, none) && strstr(why, "needs --docker-image"));
    const char *empty[] = { "execute", "--docker-image=" };
    CHECK(!parse(&o, why, 2, empty) && strstr(why, "needs --docker-image"));
    const char *no_command[] = { "execute", "--docker-image=x", "--command=" };
    CHECK(!parse(&o, why, 3, no_command) && strstr(why, "--command is empty"));
}

static void test_mistakes(void) {
    at_execution_options o;
    char                 why[256];

    /* There is no --master of its own, nor a name: Atlas names the task. */
    const char *master[] = { "execute", "--master=127.0.0.1:7401", "--docker-image=x" };
    CHECK(!parse(&o, why, 3, master) && strstr(why, "no option --master=127.0.0.1:7401"));
    const char *name[] = { "execute", "--name", "a", "--docker-image=x" };
    CHECK(!parse(&o, why, 4, name) && strstr(why, "no option --name"));

    /* An option that is only like one, a value that is missing, and the
     * arguments of the old atlas run. */
    const char *like[] = { "execute", "--docker-images=x" };
    CHECK(!parse(&o, why, 2, like) && strstr(why, "no option --docker-images=x"));
    const char *missing[] = { "execute", "--docker-image" };
    CHECK(!parse(&o, why, 2, missing) && strstr(why, "--docker-image needs a value"));
    const char *words[] = { "execute", "--docker-image=x", "sleep", "1" };
    CHECK(!parse(&o, why, 4, words) && strstr(why, "\"sleep\" does not belong here"));
}

static void test_mounts(void) {
    at_execution_options o;
    char                 why[256];
    const char          *args[3];
    at_task              t;

    /* Any number, both ways, and only to read. */
    const char *two[] = { "execute", "--docker-image=x", "--mount=data:/app/storage", "--mount", "config:/etc/app.php:ro" };
    CHECK(parse(&o, why, 5, two) && o.nmounts == 2);
    CHECK(!strcmp(o.mounts[0].volume, "data") && !strcmp(o.mounts[0].path, "/app/storage") && !o.mounts[0].read_only);
    CHECK(!strcmp(o.mounts[1].volume, "config") && !strcmp(o.mounts[1].path, "/etc/app.php") && o.mounts[1].read_only);

    /* The task mounts them. */
    at_execution_task(&o, "x-1", args, &t);
    CHECK(t.nmounts == 2 && t.mounts == o.mounts);
    at_execution_free(&o);

    /* What is not a mount says how to write one. */
    const char *bad[] = { "execute", "--docker-image=x", "--mount=data" };
    CHECK(!parse(&o, why, 3, bad) && strstr(why, "\"data\" is not a mount: write VOLUME:PATH"));
    const char *relative[] = { "execute", "--docker-image=x", "--mount=data:app" };
    CHECK(!parse(&o, why, 3, relative) && strstr(why, "is not a mount"));
    const char *rw[] = { "execute", "--docker-image=x", "--mount=data:/app:rw" };
    CHECK(!parse(&o, why, 3, rw) && strstr(why, "is not a mount"));
    const char *missing[] = { "execute", "--docker-image=x", "--mount" };
    CHECK(!parse(&o, why, 3, missing) && strstr(why, "--mount needs a value"));
    at_execution_free(&o);
}

static void test_task(void) {
    at_execution_options o = { .image = "ubuntu:latest", .command = "sleep 3600" };
    const char          *args[3];
    at_task              t;

    /* The command goes to the shell whole. */
    at_execution_task(&o, "x-0123456789abcdef", args, &t);
    CHECK(!strcmp(t.id, "x-0123456789abcdef") && !strcmp(t.group, "") && !strcmp(t.image, "ubuntu:latest"));
    CHECK(t.nargs == 3 && !strcmp(t.args[0], "/bin/sh") && !strcmp(t.args[1], "-c") && !strcmp(t.args[2], "sleep 3600"));
    CHECK(t.resources.cpu_milli == 100 && t.resources.memory == 64 * MB);
    CHECK(!t.nenv && !t.nports && !t.nmounts && !t.stop_ms && !t.ncheck);

    /* Without one, the image's own runs. */
    o.command = NULL;
    at_execution_task(&o, "x-1", args, &t);
    CHECK(t.nargs == 0 && !t.args);

    /* Such a task is one that a master takes. */
    at_buf     b     = { 0 };
    at_arena   arena = { 0 };
    at_execute m     = {
        7, { "n1", t }
    },
               m2;
    CHECK(at_encode_execute(&b, &m) == AT_OK && at_decode_execute(&arena, b.data, b.len, &m2) == AT_OK);
    CHECK(m2.seq == 7 && !strcmp(m2.placement.node, "n1") && m2.placement.task.resources.memory == 64 * MB);
    at_buf_free(&b);
    at_arena_free(&arena);
}

static void test_ids(void) {
    char a[AT_ID_MAX + 1], b[AT_ID_MAX + 1];
    at_execution_new_id(a);
    at_execution_new_id(b);
    CHECK(strlen(a) == 18 && !strncmp(a, "x-", 2) && strspn(a + 2, "0123456789abcdef") == 16);
    CHECK(at_id_valid(a) && strcmp(a, b) != 0);
}

/**
 * Adds a node to a view.
 * @param v       the view
 * @param id      the node's ID
 * @param status  an at_node_status
 * @param free    the memory that it has left, in MB
 */
static void add_node(at_view *v, const char *id, uint8_t status, uint64_t free) {
    at_view_node *n         = at_xcalloc(1, sizeof *n);
    n->info.id              = id;
    n->info.status          = status;
    n->info.total.cpu_milli = 1000;
    n->info.total.memory    = 1024 * MB;
    n->info.used.memory     = (1024 - free) * MB;
    v->nodes                = at_xrealloc(v->nodes, (v->nnodes + 1) * sizeof *v->nodes);
    v->nodes[v->nnodes++]   = n;
}

static void test_choosing(void) {
    at_execution_options o = { .image = "busybox" };
    const char          *args[3];
    at_task              t;
    at_view              v = { 0 };
    at_execution_task(&o, "x-1", args, &t);
    CHECK(at_execution_choose(&v, &t) == NULL);

    /* The most free memory, of those that are up and have room. */
    add_node(&v, "small", AT_NODE_UP, 100);
    add_node(&v, "big", AT_NODE_UP, 500);
    add_node(&v, "down", AT_NODE_DOWN, 900);
    add_node(&v, "full", AT_NODE_UP, 32);
    CHECK(!strcmp(at_execution_choose(&v, &t), "big"));
    v.nodes[1]->info.used.cpu_milli = 950;
    CHECK(!strcmp(at_execution_choose(&v, &t), "small"));
    v.nodes[0]->info.status = AT_NODE_LOST;
    CHECK(at_execution_choose(&v, &t) == NULL);
    at_view_clear(&v);
}

static void test_volumes(void) {
    at_execution_options o = {
        .image = "busybox", .mounts = { { "data", "/data", 0 }, { "config", "/etc/app", 1 } },
             .nmounts = 1
    };
    const char *args[3], *both[] = { "data", "config" };
    at_task     t;
    at_view     v = { 0 };
    char        why[128];
    at_execution_task(&o, "x-1", args, &t);

    /* Only a node that offers the volume will do, however much room others have. */
    add_node(&v, "roomy", AT_NODE_UP, 900);
    CHECK(at_execution_choose(&v, &t) == NULL);
    at_execution_why_not(&v, &t, why, sizeof why);
    CHECK(!strcmp(why, "no connected node has the volume data"));
    add_node(&v, "data", AT_NODE_UP, 100);
    v.nodes[1]->info.volumes  = both;
    v.nodes[1]->info.nvolumes = 1;
    CHECK(!strcmp(at_execution_choose(&v, &t), "data"));

    /* Each volume is somewhere, but not both on one node. */
    o.nmounts = 2;
    at_execution_task(&o, "x-1", args, &t);
    add_node(&v, "config", AT_NODE_UP, 100);
    v.nodes[2]->info.volumes  = both + 1;
    v.nodes[2]->info.nvolumes = 1;
    CHECK(at_execution_choose(&v, &t) == NULL);
    at_execution_why_not(&v, &t, why, sizeof why);
    CHECK(!strcmp(why, "no connected node has all the volumes it needs"));

    /* Until one has both. */
    v.nodes[1]->info.nvolumes = 2;
    CHECK(!strcmp(at_execution_choose(&v, &t), "data"));

    /* With its volumes but no room, it is the room. */
    v.nodes[1]->info.used.memory = v.nodes[1]->info.total.memory;
    at_execution_why_not(&v, &t, why, sizeof why);
    CHECK(!strcmp(why, "no connected node has room for this task"));
    at_view_clear(&v);
}

static void test_answers(void) {
    /* The view was out of date: another node may do. */
    CHECK(at_execution_retry(AT_CLAIM_NO_FIT) && at_execution_retry(AT_CLAIM_UNKNOWN_NODE) && at_execution_retry(AT_CLAIM_NO_VOLUME));

    /* Anything else is final. */
    int final[] = { AT_CLAIM_DUPLICATE, AT_CLAIM_CONDITION, AT_CLAIM_QUOTA, AT_CLAIM_FENCED, AT_CLAIM_PORT_TAKEN, AT_CLAIM_UNSEEN, AT_CLAIM_RECOVERING };
    for (size_t i = 0; i < sizeof final / sizeof *final; i++) {
        CHECK(!at_execution_retry(final[i]));
    }
}

static void test_status(void) {
    at_task_status s = {
        { "cli", "x-1" },
        AT_TASK_EXITED,
        3,
        "",
        AT_HEALTH_UNCHECKED
    };
    CHECK(at_execution_status(&s) == 3);
    s.exit_code = 0;
    CHECK(at_execution_status(&s) == 0);
    s.state = AT_TASK_FAILED;
    CHECK(at_execution_status(&s) == 1);
    s.state = AT_TASK_LOST;
    CHECK(at_execution_status(&s) == 1);
}

int main(void) {
    test_options();
    test_mistakes();
    test_mounts();
    test_task();
    test_ids();
    test_choosing();
    test_volumes();
    test_answers();
    test_status();
    puts("test_execute ok");
    return 0;
}
