/*
 * Test-only: makes writing an output to disk take as long as a test needs, loaded with DYLD_INSERT_LIBRARIES by
 * cli_execution_test.py. It is not part of any build of the CLI.
 *
 * RSE_SLOW_SYNC=<seconds>   how long each fsync waits first
 */
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int my_fsync(int fd) {
    const char *value = getenv("RSE_SLOW_SYNC");
    if (value) {
        struct timespec wait = {(time_t)atoi(value), 0};
        nanosleep(&wait, 0);
    }
    return fsync(fd);
}

__attribute__((used)) static const struct { const void *a; const void *b; } interpose_fsync
    __attribute__((section("__DATA,__interpose"))) = {(const void *)my_fsync, (const void *)fsync};
