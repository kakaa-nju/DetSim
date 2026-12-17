#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static int finish(int code) {
  if (code == 0) {
    write(1, "FSEXT_OK\n", 9);
  } else {
    char message[] = "FSEXT_FAIL:00\n";
    message[11] = (char)('0' + code / 10);
    message[12] = (char)('0' + code % 10);
    write(1, message, sizeof(message) - 1);
  }
  return code;
}

int main(void) {
  const char *dir = "/dqlite-ext";
  const char *file = "/dqlite-ext/data";
  if (mkdir(dir, 0700) != 0) return finish(1);

  struct statx sx;
  if (statx(AT_FDCWD, dir, 0, STATX_BASIC_STATS, &sx) != 0 ||
      !S_ISDIR(sx.stx_mode))
    return finish(2);

  int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return finish(3);
  if (fallocate(fd, 0, 0, 8192) != 0) return finish(4);

  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != 8192) return finish(5);
  if (pwrite(fd, "abcdefghij", 10, 100) != 10) return finish(6);
  char buf[16] = {0};
  if (pread(fd, buf, 4, 102) != 4 || memcmp(buf, "cdef", 4) != 0)
    return finish(7);
  if (lseek(fd, 0, SEEK_CUR) != 0) return finish(8);

  struct iovec vectors[2] = {{.iov_base = (void *)"HELLO", .iov_len = 5},
                             {.iov_base = (void *)"!", .iov_len = 1}};
  if (pwritev(fd, vectors, 2, 200) != 6) return finish(9);
  memset(buf, 0, sizeof(buf));
  if (pread(fd, buf, 6, 200) != 6 || memcmp(buf, "HELLO!", 6) != 0)
    return finish(10);
  if (posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL) != 0) return finish(11);
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) return finish(12);
  if (flock(fd, LOCK_UN) != 0) return finish(13);
  if (close(fd) != 0) return finish(14);

  int mfd = memfd_create("dqlite-shm", MFD_CLOEXEC);
  if (mfd < 0) return finish(15);
  if (ftruncate(mfd, 4096) != 0) return finish(16);
  if (pwrite(mfd, "xyz", 3, 10) != 3) return finish(17);
  memset(buf, 0, sizeof(buf));
  if (pread(mfd, buf, 3, 10) != 3 || memcmp(buf, "xyz", 3) != 0)
    return finish(18);
  if (fstat(mfd, &st) != 0 || st.st_size != 4096) return finish(19);
  if (close(mfd) != 0) return finish(20);
  if (pread(mfd, buf, 1, 0) != -1 || errno != EBADF) return finish(21);

  void *old = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (old == MAP_FAILED) return finish(22);
  strcpy(old, "mremap-data");
  void *moved = mremap(old, 4096, 8192, MREMAP_MAYMOVE);
  if (moved == MAP_FAILED || memcmp(moved, "mremap-data", 11) != 0)
    return finish(23);
  strcpy((char *)moved + 4096, "tail");
  if (munmap(moved, 8192) != 0) return finish(24);

  if (rmdir(dir) != -1 || errno != ENOTEMPTY) return finish(25);
  if (unlink(file) != 0) return finish(26);
  if (rmdir(dir) != 0) return finish(27);
  return finish(0);
}
