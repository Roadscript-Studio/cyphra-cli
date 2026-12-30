/*
 * Test-only: stands in for the memory figures of the computer, loaded with DYLD_INSERT_LIBRARIES by
 * cli_resource_test.py. It is not part of any build of the CLI.
 *
 * RSE_TEST_MEMSIZE=<bytes>   the installed memory; `fail` makes it unreadable
 * RSE_TEST_PRESSURE=<level>  1 normal, 2 warning, 4 critical; `fail` makes it unreadable
 *                           a list such as `1,1,4` answers successive readings in turn, the last one repeating
 *
 * Without a variable the computer's own figure is passed through.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>

static int answer(const char *value, void *out, size_t *length, size_t size) {
    if (strcmp(value, "fail") == 0 || out == 0 || length == 0 || *length < size) {
        errno = ENOENT;
        return -1;
    }
    const uint64_t number = strtoull(value, 0, 10);
    memcpy(out, &number, size); /* little-endian: the low bytes are the value */
    *length = size;
    return 0;
}

static int my_sysctlbyname(const char *name, void *out, size_t *length, void *in, size_t inLength) {
    const char *value;
    if (name && strcmp(name, "hw.memsize") == 0 && (value = getenv("RSE_TEST_MEMSIZE")) != 0) {
        return answer(value, out, length, sizeof(uint64_t));
    }
    if (name && strcmp(name, "kern.memorystatus_vm_pressure_level") == 0 &&
        (value = getenv("RSE_TEST_PRESSURE")) != 0) {
        static int readings = 0;
        for (int skip = readings++; skip > 0 && strchr(value, ',') != 0; --skip) {
            value = strchr(value, ',') + 1;
        }
        return answer(value, out, length, sizeof(int));
    }
    return sysctlbyname(name, out, length, in, inLength);
}

__attribute__((used)) static const struct { const void *a; const void *b; } interpose_sysctlbyname
    __attribute__((section("__DATA,__interpose"))) = {(const void *)my_sysctlbyname, (const void *)sysctlbyname};
