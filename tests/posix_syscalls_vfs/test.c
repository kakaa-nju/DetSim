#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(int cond, const char *name) {
    if (!cond) {
        fprintf(stderr, "FAIL:%s (errno=%d)\n", name, errno);
        exit(1);
    }
}

int main(void) {
    /* 1. getrusage */
    struct rusage ru;
    memset(&ru, 0xaa, sizeof(ru));
    check(getrusage(RUSAGE_SELF, &ru) == 0, "getrusage_self");
    check(ru.ru_utime.tv_sec == 0 && ru.ru_stime.tv_sec == 0, "getrusage_zeroed");
    check(getrusage(RUSAGE_CHILDREN, &ru) == 0, "getrusage_children");
    check(getrusage(RUSAGE_THREAD, &ru) == 0, "getrusage_thread");
    errno = 0;
    check(getrusage(999, &ru) == -1 && errno == EINVAL, "getrusage_einval");
    printf("PASS:getrusage\n");

    /* 2. wait4 / waitpid -> ECHILD */
    int st = 0;
    errno = 0;
    check(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD, "wait4_echild");
    printf("PASS:wait4\n");

    /* 3. prlimit64 write + getrlimit readback */
    struct rlimit orig = {0}, next = {0}, cur = {0};
    check(prlimit(0, RLIMIT_NOFILE, NULL, &orig) == 0, "prlimit64_get");
    next = orig;
    if (next.rlim_cur > 128) next.rlim_cur = 128;
    check(prlimit(0, RLIMIT_NOFILE, &next, &cur) == 0, "prlimit64_set");
    check(cur.rlim_cur == orig.rlim_cur, "prlimit64_old");
    check(getrlimit(RLIMIT_NOFILE, &cur) == 0 && cur.rlim_cur == next.rlim_cur, "prlimit64_verify");
    printf("PASS:prlimit64_write\n");

    /* 4. Synthetic /dev/urandom */
    int ufd = open("/dev/urandom", O_RDONLY);
    check(ufd >= 0, "urandom_open");
    unsigned char rbuf[16] = {0};
    check(read(ufd, rbuf, sizeof(rbuf)) == (ssize_t)sizeof(rbuf), "urandom_read");
    close(ufd);
    int nonzero = 0;
    for (size_t i = 0; i < sizeof(rbuf); ++i) if (rbuf[i] != 0) nonzero = 1;
    check(nonzero, "urandom_nonzero");
    printf("PASS:urandom\n");

    /* 5. Open-fd unlink (orphan inode read/write/close) */
    int fd1 = open("/orphan_test.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd1 >= 0, "orphan_open");
    check(write(fd1, "hello", 5) == 5, "orphan_write");
    check(unlink("/orphan_test.txt") == 0, "orphan_unlink");
    errno = 0;
    check(open("/orphan_test.txt", O_RDONLY) == -1 && errno == ENOENT, "orphan_gone");
    check(lseek(fd1, 0, SEEK_SET) == 0, "orphan_lseek");
    char buf[16] = {0};
    check(read(fd1, buf, 5) == 5 && memcmp(buf, "hello", 5) == 0, "orphan_read");
    check(close(fd1) == 0, "orphan_close");
    printf("PASS:open_fd_unlink\n");

    /* 6. Open-fd rename + overwrite already-open target */
    int f_old = open("/target.conf", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(f_old >= 0 && write(f_old, "old", 3) == 3, "rename_old_create");
    int f_tmp = open("/target.tmp", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(f_tmp >= 0 && write(f_tmp, "new", 3) == 3, "rename_tmp_create");
    /* Rename while BOTH source (f_tmp) and target (f_old) are open! */
    check(rename("/target.tmp", "/target.conf") == 0, "rename_open_both");
    check(lseek(f_old, 0, SEEK_SET) == 0, "rename_old_lseek");
    memset(buf, 0, sizeof(buf));
    check(read(f_old, buf, 3) == 3 && memcmp(buf, "old", 3) == 0, "rename_old_still_old");
    check(close(f_old) == 0 && close(f_tmp) == 0, "rename_close_both");
    int f_new = open("/target.conf", O_RDONLY);
    check(f_new >= 0, "rename_reopen");
    memset(buf, 0, sizeof(buf));
    check(read(f_new, buf, 3) == 3 && memcmp(buf, "new", 3) == 0, "rename_new_content");
    check(close(f_new) == 0, "rename_close_new");
    printf("PASS:open_fd_rename\n");

    fflush(stdout);
    return 0;
}
