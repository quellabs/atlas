#include "master/files.h"

#include "core/util.h"

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#define WARN_MS 60000 /* between two warnings, while it lasts */

static uint64_t warn_at;

/**
 * Raises the limit on open files to what the system lets us have. The lower
 * one that a program starts with is for those that use select().
 */
void at_files_raise(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == limit.rlim_max) {
        return;
    }

    /* If it is refused, what we have still works. */
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
        at_log("warning: cannot raise the limit on open files");
    }
}

/**
 * Checks whether we have run out of files, by opening one: libuv closes the
 * connections that it has no file for, and does not tell us.
 * @return  nonzero if we have
 */
int at_files_out(void) {
    int file = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return errno == EMFILE;
    }
    close(file);
    return 0;
}

/**
 * Called every second: says so if we have run out of files.
 * @param now  the time, in milliseconds
 */
void at_files_tick(uint64_t now) {
    struct rlimit limit;
    if (now < warn_at || !at_files_out() || getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        return;
    }

    warn_at = now + WARN_MS;
    at_log("warning: this master has all %llu files open that it may, one for every connection: nobody else can connect. Raise the limit (LimitNOFILE= with systemd, or ulimit -Hn), and restart it", (unsigned long long)limit.rlim_cur);
}
#else

/**
 * Does nothing: Windows has no such limit.
 */
void at_files_raise(void) {
}

/**
 * Checks whether we have run out of files. Windows has no such limit.
 * @return  0
 */
int at_files_out(void) {
    return 0;
}

/**
 * Does nothing: Windows has no such limit.
 * @param now  the time, in milliseconds
 */
void at_files_tick(uint64_t now) {
    (void)now;
}
#endif
