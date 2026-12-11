#include "check.h"
#include "worker/label.h"

#include <stdlib.h>
#include <string.h>

int main(void) {
    const char *args[] = { "--password=hush" }, *env[] = { "KEY=hush" }, *check[] = { "hush" };
    at_port     port  = { 80, 8080, AT_TCP, 0 };
    at_mount    mount = { "data", "/data", 1 };
    at_task     task  = {
        .id = "web.1", .group = "web", .image = "nginx", .resources = { 500, 1 << 30 },
                   .args = args, .env = env, .ports = &port, .mounts = &mount, .nargs = 1, .nenv = 1, .nports = 1, .nmounts = 1, .stop_ms = 3000, .check = check, .ncheck = 1, .check_ms = 1000, .grace_ms = 1000
    };
    char         *text  = at_label_write("services", &task);
    at_buf        b     = { 0 };
    at_arena      arena = { 0 };
    at_task_start m;
    CHECK(at_label_read(text, "services", "web.1", &b) && at_decode_task_start(&arena, b.data, b.len, &m) == AT_OK);
    CHECK(!strcmp(m.owner, "services") && !strcmp(m.task.id, "web.1") && !strcmp(m.task.group, "web") && !strcmp(m.task.image, "nginx"));
    CHECK(m.task.resources.cpu_milli == 500 && m.task.resources.memory == 1 << 30 && m.task.stop_ms == 3000);
    CHECK(m.task.nports == 1 && m.task.ports[0].host == 80 && m.task.nmounts == 1 && !strcmp(m.task.mounts[0].volume, "data"));

    /* Nothing that may be secret is in it: "hus", in hexadecimal. */
    CHECK(!m.task.nargs && !m.task.nenv && !m.task.ncheck && !strstr(text, "687573"));

    /* What is not valid is refused. */
    CHECK(!at_label_read(text, "services", "web.2", &b) && !at_label_read(text, "other", "web.1", &b));
    CHECK(!at_label_read(NULL, "services", "web.1", &b) && !at_label_read("", "services", "web.1", &b));
    CHECK(!at_label_read("1:", "services", "web.1", &b) && !at_label_read("1:abc", "services", "web.1", &b));
    CHECK(!at_label_read("1:0x", "services", "web.1", &b) && !at_label_read(text + 2, "services", "web.1", &b));
    *text = '9';
    CHECK(!at_label_read(text, "services", "web.1", &b));
    *text                  = '1';
    text[strlen(text) - 2] = '\0';
    CHECK(!at_label_read(text, "services", "web.1", &b));

    free(text);
    at_buf_free(&b);
    at_arena_free(&arena);
    puts("test_label ok");
    return 0;
}
