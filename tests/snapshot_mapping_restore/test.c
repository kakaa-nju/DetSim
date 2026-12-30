/*
 * Regression test for DetSim snapshot mapping restoration:
 *   Layer 1 ("stack"): grows [stack] by >= 256 KiB via recursion, then backtracks
 *                      across CrashRestart (shallow boot [stack] <-> deep [stack]).
 *   Layer 2 ("filemap"): maps a host file MAP_PRIVATE in __attribute__((constructor))
 *                        (before startup_syscall), dirties page 0 with a COW marker,
 *                        munmaps it in main(), and verifies backtracking restores both
 *                        the file-backed VMA and the private COW page.
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint32_t *g_file_map = NULL;
volatile int g_stack_ok = 0;
volatile int g_filemap_ok = 0;

__attribute__((constructor))
static void setup_file_mapping(void) {
    const char *path = getenv("DETSIM_TEST_BACKING_FILE");
    if (!path || !path[0]) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return;
    g_file_map = (uint32_t *)p;
    /* Dirty page 0 with private COW marker; leave page 1 untouched from disk */
    g_file_map[0] = 0xCAFEBABEU;
}

__attribute__((noinline))
static uint32_t grow_stack_and_sum(int depth) {
    volatile uint8_t buf[4096];
    for (int i = 0; i < 4096; i += 64) {
        buf[i] = (uint8_t)((depth + i) & 0xFF);
    }
    if (depth > 0) {
        return buf[0] + grow_stack_and_sum(depth - 1);
    }
    /* Issue a syscall while [stack] is deeply expanded */
    (void)getpid();
    return buf[0];
}

int main(int argc, char **argv) {
    const char *mode = (argc > 1) ? argv[1] : "stack";

    if (strcmp(mode, "stack") == 0) {
        uint32_t s = grow_stack_and_sum(70); /* ~280 KiB stack expansion */
        if (s > 0) g_stack_ok = 1;
        (void)getpid();
        return 0;
    }

    if (strcmp(mode, "filemap") == 0) {
        if (!g_file_map) {
            fprintf(stderr, "missing file mapping\n");
            return 2;
        }
        /* Syscall marker BEFORE munmap */
        (void)getpid();
        /* Verify COW page 0 and disk page 1 */
        if (g_file_map[0] == 0xCAFEBABEU && g_file_map[1024] == 0x11223344U) {
            g_filemap_ok = 1;
        }
        if (munmap(g_file_map, 8192) != 0) {
            fprintf(stderr, "munmap failed\n");
            return 3;
        }
        /* Syscall marker AFTER munmap */
        (void)getpid();
        return 0;
    }

    return 1;
}
