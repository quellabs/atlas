/* The master's limit on open files. */
#include "check.h"
#include "master/files.h"

#include <stdio.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

static void test_limit(void) {
    struct rlimit limit = { 64, 128 };
    int           files[128], n = 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    at_files_raise();
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur == 128 && limit.rlim_max == 128);
    CHECK(!at_files_out());

    /* More fit than before, and that they are used up is noticed. */
    while (n < 128 && (files[n] = open("/dev/null", O_RDONLY)) >= 0) {
        n++;
    }
    CHECK(n > 64 && n < 128 && at_files_out());

    close(files[--n]);
    CHECK(!at_files_out());
    while (n > 0) {
        close(files[--n]);
    }
}
#else
static void test_limit(void) {
    at_files_raise();
    CHECK(!at_files_out());
}
#endif

int main(void) {
    test_limit();
    puts("test_files ok");
    return 0;
}
