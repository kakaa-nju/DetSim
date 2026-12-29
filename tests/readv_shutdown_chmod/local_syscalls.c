#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static void report(const char *msg) {
  (void)write(1, msg, strlen(msg));
}

#define CHECK(cond, tag)                                \
  do {                                                  \
    if (!(cond)) {                                      \
      report("FAIL:" tag "\n");                         \
      return 1;                                         \
    }                                                   \
  } while (0)

int main(void) {
  /* ---- 1. chmod / fchmod / fchmodat ---- */
  CHECK(mkdir("/testdir", 0700) == 0, "mkdir");
  int fd = open("/testdir/file.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0, "open_create");
  CHECK(write(fd, "ABCDEFGHIJ", 10) == 10, "write_file");

  /* SYS_chmod: set 0400, verify stat + statx + access */
  CHECK(syscall(SYS_chmod, "/testdir/file.txt", 0400) == 0, "sys_chmod_0400");
  struct stat st;
  CHECK(stat("/testdir/file.txt", &st) == 0, "stat_after_chmod");
  CHECK(S_ISREG(st.st_mode), "chmod_preserves_ifreg");
  CHECK((st.st_mode & 07777) == 0400, "chmod_mode_0400");

  struct statx sx;
  CHECK(statx(AT_FDCWD, "/testdir/file.txt", 0, STATX_BASIC_STATS, &sx) == 0, "statx_after_chmod");
  CHECK((sx.stx_mode & 07777) == 0400, "statx_mode_0400");
  CHECK(access("/testdir/file.txt", R_OK) == 0, "access_r_ok");
  errno = 0;
  CHECK(access("/testdir/file.txt", W_OK) == -1 && errno == EACCES, "access_w_eacces");

  /* SYS_fchmod: set 0750, verify fstat + access */
  CHECK(syscall(SYS_fchmod, fd, 0750) == 0, "sys_fchmod_0750");
  CHECK(fstat(fd, &st) == 0, "fstat_after_fchmod");
  CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0750, "fchmod_mode_0750");
  CHECK(access("/testdir/file.txt", R_OK | W_OK | X_OK) == 0, "access_rwx_ok");

  /* SYS_fchmodat: relative to dirfd, set 0644 */
  int dfd = open("/testdir", O_RDONLY | O_DIRECTORY);
  CHECK(dfd >= 0, "open_dir");
  CHECK(syscall(SYS_fchmodat, dfd, "file.txt", 0644) == 0, "sys_fchmodat_0644");
  CHECK(stat("/testdir/file.txt", &st) == 0 && (st.st_mode & 07777) == 0644, "fchmodat_mode_0644");
  CHECK(syscall(SYS_fchmod, dfd, 0755) == 0, "fchmod_dir");
  CHECK(fstat(dfd, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0755, "fchmod_dir_mode");
  CHECK(close(dfd) == 0, "close_dir");

  /* chmod/fchmod error cases */
  errno = 0;
  CHECK(syscall(SYS_chmod, "/testdir/missing", 0600) == -1 && errno == ENOENT, "chmod_enoent");
  errno = 0;
  CHECK(syscall(SYS_fchmod, 999, 0600) == -1 && errno == EBADF, "fchmod_ebadf");

  report("PASS:chmod_fchmod_fchmodat\n");

  /* ---- 2. readv on regular file ---- */
  CHECK(lseek(fd, 0, SEEK_SET) == 0, "lseek_0");
  char b0[3] = {0}, b1[4] = {0}, b2[5] = {0};
  struct iovec vec[4] = {
    {.iov_base = b0, .iov_len = 3},
    {.iov_base = NULL, .iov_len = 0},
    {.iov_base = b1, .iov_len = 4},
    {.iov_base = b2, .iov_len = 5},
  };
  ssize_t n = readv(fd, vec, 4);
  CHECK(n == 10, "readv_file_len");
  CHECK(memcmp(b0, "ABC", 3) == 0 && memcmp(b1, "DEFG", 4) == 0 && memcmp(b2, "HIJ", 3) == 0,
        "readv_file_data");
  /* EOF */
  CHECK(readv(fd, vec, 4) == 0, "readv_file_eof");

  /* EFAULT on invalid base leaves file offset unchanged */
  CHECK(lseek(fd, 2, SEEK_SET) == 2, "lseek_2");
  struct iovec bad_vec[1] = {{.iov_base = (void *)0x1000, .iov_len = 4}};
  errno = 0;
  CHECK(readv(fd, bad_vec, 1) == -1 && errno == EFAULT, "readv_efault");
  CHECK(lseek(fd, 0, SEEK_CUR) == 2, "readv_efault_offset_preserved");

  /* EINVAL on iovcnt > 1024 */
  errno = 0;
  CHECK(readv(fd, vec, 1025) == -1 && errno == EINVAL, "readv_einval_iovcnt");
  CHECK(close(fd) == 0, "close_file");

  /* EBADF on O_WRONLY */
  int wfd = open("/testdir/file.txt", O_WRONLY);
  CHECK(wfd >= 0, "open_wronly");
  errno = 0;
  CHECK(readv(wfd, vec, 1) == -1 && errno == EBADF, "readv_wronly_ebadf");
  CHECK(close(wfd) == 0, "close_wronly");

  report("PASS:readv_file\n");

  /* ---- 3. readv + fchmod on pipe ---- */
  int pfd[2];
  CHECK(pipe2(pfd, O_NONBLOCK) == 0, "pipe2");
  CHECK(syscall(SYS_fchmod, pfd[0], 0600) == 0, "fchmod_pipe");
  errno = 0;
  CHECK(readv(pfd[0], vec, 1) == -1 && errno == EAGAIN, "readv_pipe_eagain");
  CHECK(write(pfd[1], "1234567", 7) == 7, "pipe_write");
  memset(b0, 0, sizeof(b0));
  memset(b1, 0, sizeof(b1));
  struct iovec pvec[2] = {{b0, 3}, {b1, 4}};
  CHECK(readv(pfd[0], pvec, 2) == 7, "readv_pipe_len");
  CHECK(memcmp(b0, "123", 3) == 0 && memcmp(b1, "4567", 4) == 0, "readv_pipe_data");
  CHECK(close(pfd[1]) == 0, "pipe_close_wr");
  CHECK(readv(pfd[0], pvec, 2) == 0, "readv_pipe_eof");

  /* shutdown on pipe -> ENOTSOCK */
  errno = 0;
  CHECK(shutdown(pfd[0], SHUT_RD) == -1 && errno == ENOTSOCK, "shutdown_pipe_enotsock");
  CHECK(close(pfd[0]) == 0, "pipe_close_rd");

  report("PASS:readv_pipe\n");

  /* ---- 4. readv on eventfd ---- */
  int efd = eventfd(5, EFD_NONBLOCK);
  CHECK(efd >= 0, "eventfd");
  uint32_t lo = 0, hi = 0;
  struct iovec small_vec[1] = {{&lo, 4}};
  errno = 0;
  CHECK(readv(efd, small_vec, 1) == -1 && errno == EINVAL, "readv_efd_einval");
  struct iovec evec[2] = {{&lo, 4}, {&hi, 4}};
  CHECK(readv(efd, evec, 2) == 8, "readv_efd_ok");
  uint64_t combined = ((uint64_t)hi << 32) | lo;
  CHECK(combined == 5, "readv_efd_val");
  errno = 0;
  CHECK(readv(efd, evec, 2) == -1 && errno == EAGAIN, "readv_efd_eagain");
  CHECK(close(efd) == 0, "close_efd");

  report("PASS:readv_eventfd\n");

  /* ---- 5. shutdown error cases + fchmod on socket ---- */
  errno = 0;
  CHECK(shutdown(999, SHUT_RDWR) == -1 && errno == EBADF, "shutdown_ebadf");

  int s = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(s >= 0, "socket_tcp");
  CHECK(syscall(SYS_fchmod, s, 0600) == 0, "fchmod_socket");
  errno = 0;
  CHECK(shutdown(s, 99) == -1 && errno == EINVAL, "shutdown_einval");
  errno = 0;
  CHECK(shutdown(s, SHUT_RDWR) == -1 && errno == ENOTCONN, "shutdown_enotconn");

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(19090);
  CHECK(bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0, "bind");
  CHECK(listen(s, 4) == 0, "listen");
  CHECK(shutdown(s, SHUT_RD) == 0, "shutdown_listen_rd");
  CHECK(close(s) == 0, "close_sock");

  report("PASS:shutdown_errors\n");
  return 0;
}
