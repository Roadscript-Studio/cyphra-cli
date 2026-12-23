/*
 * Test-only fault injection for macOS, loaded with DYLD_INSERT_LIBRARIES by cli_fault_injection_test.py.
 * It is not part of any build of the CLI.
 *
 * RSE_FAULT=interrupt:<stage>   raise SIGINT when the stage is reached
 * RSE_FAULT=nomem:<stage>       from the stage on, every allocation of 100 kB or more fails
 * RSE_FAULT=nth:<n>             only the n-th allocation of 100 kB or more fails
 * RSE_FAULT=count               report how many such allocations there were (on exit, to RSE_FAULT_REPORT)
 * RSE_FAULT=create:<stage>      another program creates the file named by RSE_FAULT_CREATE when the stage is reached
 * RSE_UNSUPPORTED=renamex[,link]  behave like a file system without exclusive rename, or also without hard links
 *
 * Stages: load (the input named by RSE_FAULT_INPUT is opened), work (embedding or decoding starts), encode
 * (it has finished), write (half of the temporary output is on disk), readback (the temporary output is opened for
 * verification), publish (just before the rename), published (just after it). Every stage that is passed is appended
 * to the file named by RSE_FAULT_TRACE, so a test can confirm that the injection points are where they claim to be.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BIG 100000u

static int clock_calls = 0;
static int failing = 0;
static long big_allocations = 0;
static int temporary_fd = -1;
static int armed_stage_reached = 0;
static int input_opened = 0;

static const char *fault(void) {
    const char *value = getenv("RSE_FAULT");
    return value ? value : "";
}

static int wants(const char *kind, const char *stage) {
    const char *f = fault();
    const size_t n = strlen(kind);
    return strncmp(f, kind, n) == 0 && f[n] == ':' && strcmp(f + n + 1, stage) == 0;
}

static void record(const char *stage) {
    static char recorded[256];
    const char *path = getenv("RSE_FAULT_TRACE");
    if (path == 0 || strstr(recorded, stage) != 0) return;
    strlcat(recorded, stage, sizeof recorded);
    strlcat(recorded, " ", sizeof recorded);
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    write(fd, stage, strlen(stage));
    write(fd, "\n", 1);
    close(fd);
}

static void reach(const char *stage) {
    record(stage);
    if (armed_stage_reached) return;
    if (wants("interrupt", stage)) {
        armed_stage_reached = 1;
        raise(SIGINT);
    } else if (wants("nomem", stage)) {
        armed_stage_reached = 1;
        failing = 1;
    } else if (wants("create", stage)) {
        armed_stage_reached = 1;
        const char *path = getenv("RSE_FAULT_CREATE");
        const int fd = path ? open(path, O_WRONLY | O_CREAT | O_EXCL, 0600) : -1;
        if (fd >= 0) {
            write(fd, "intruder", 8);
            close(fd);
        }
    }
}

static int refuse(size_t size) {
    if (size < BIG) return 0;
    ++big_allocations;
    if (strncmp(fault(), "nth:", 4) == 0) return big_allocations == atol(fault() + 4);
    return failing;
}

static void *my_malloc(size_t size) {
    if (refuse(size)) { errno = ENOMEM; return 0; }
    return malloc(size);
}

static void *my_calloc(size_t count, size_t size) {
    if (refuse(count * size)) { errno = ENOMEM; return 0; }
    return calloc(count, size);
}

static int my_posix_memalign(void **out, size_t alignment, size_t size) {
    if (refuse(size)) return ENOMEM;
    return posix_memalign(out, alignment, size);
}

/* The CLI reads the monotonic clock right before and right after embedding or decoding. Process start-up also reads
 * it, so only the reads after the input has been opened and loaded count. */
static void clock_read(clockid_t id) {
    if (!input_opened || (id != CLOCK_MONOTONIC_RAW && id != CLOCK_MONOTONIC)) return;
    ++clock_calls;
    if (clock_calls == 1) reach("work");
    if (clock_calls == 2) reach("encode");
}

static int my_clock_gettime(clockid_t id, struct timespec *out) {
    clock_read(id);
    return clock_gettime(id, out);
}

static uint64_t my_clock_gettime_nsec_np(clockid_t id) {
    clock_read(id);
    return clock_gettime_nsec_np(id);
}

static void seen(const char *path, int writing) {
    const char *input = getenv("RSE_FAULT_INPUT");
    if (path == 0) return;
    if (input && strcmp(path, input) == 0) {
        input_opened = 1;
        reach("load");
    }
    if (!writing && strstr(path, ".rse-tmp-")) reach("readback");
}

static FILE *my_fopen(const char *path, const char *mode) {
    seen(path, mode && strchr(mode, 'w') != 0);
    return fopen(path, mode);
}

static int my_open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = va_arg(arguments, int);
        va_end(arguments);
    }
    const int fd = open(path, flags, mode);
    if (fd >= 0 && (flags & O_ACCMODE) == O_WRONLY && strstr(path, ".rse-tmp-")) temporary_fd = fd;
    return fd;
}

static ssize_t my_write(int fd, const void *data, size_t size) {
    if (fd == temporary_fd) {
        temporary_fd = -1;
        const ssize_t half = write(fd, data, size / 2);
        reach("write");
        return half;
    }
    return write(fd, data, size);
}

static int my_rename(const char *from, const char *to) {
    reach("publish");
    const int result = rename(from, to);
    reach("published");
    return result;
}

static int unsupported(const char *what) {
    const char *value = getenv("RSE_UNSUPPORTED");
    return value != 0 && strstr(value, what) != 0;
}

static int my_link(const char *from, const char *to) {
    if (unsupported("link")) { errno = ENOTSUP; return -1; }
    return link(from, to);
}

static int my_renamex_np(const char *from, const char *to, unsigned int flags) {
    reach("publish");
    if (unsupported("renamex")) { errno = ENOTSUP; return -1; }
    const int result = renamex_np(from, to, flags);
    reach("published");
    return result;
}

__attribute__((destructor)) static void report(void) {
    const char *path = getenv("RSE_FAULT_REPORT");
    if (path == 0) return;
    FILE *file = fopen(path, "w");
    if (file == 0) return;
    fprintf(file, "%ld\n", big_allocations);
    fclose(file);
}

#define INTERPOSE(replacement, original)                                                                  \
    __attribute__((used)) static const struct { const void *a; const void *b; } interpose_##original      \
        __attribute__((section("__DATA,__interpose"))) = {(const void *)replacement, (const void *)original};

INTERPOSE(my_malloc, malloc)
INTERPOSE(my_calloc, calloc)
INTERPOSE(my_posix_memalign, posix_memalign)
INTERPOSE(my_clock_gettime, clock_gettime)
INTERPOSE(my_clock_gettime_nsec_np, clock_gettime_nsec_np)
INTERPOSE(my_fopen, fopen)
INTERPOSE(my_open, open)
INTERPOSE(my_write, write)
INTERPOSE(my_rename, rename)
INTERPOSE(my_renamex_np, renamex_np)
INTERPOSE(my_link, link)
