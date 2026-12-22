/* fs_choice.c - tracee for the filesystem choose-point regression.
 *
 * Records the result and visible side effect of each filesystem operation in
 * globals so a batch can `p` them after stepping.  Every config uses only one
 * ChoosePoint at a time; `si 1` on every step therefore reaches the single
 * branchable call regardless of how the loader lays out the preceding ones.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

long g_open_ret = -1000;
long g_write_ret = -1000;
long g_errno = -1000;
long g_pos = -1000;
long g_lseek_ret = -1000;
long g_read_ret = -1000;
long g_buf_first = -1000;
long g_fstat_ret = -1000;
long g_fstat_size = -1000;
long g_fstat_mode = -1000;
long g_stat_ret = -1000;
long g_stat_size = -1000;
long g_stat_mode = -1000;
long g_access_ret = -1000;
long g_close_ret = -1000;
long g_unlink_ret = -1000;
long g_reopen_ret = -1000;
long g_mkdir_ret = -1000;
long g_unlinkat_ret = -1000;
long g_dir_exists = -1000;
char g_buf[16];

int main(void)
{
  const char *path = "/choice-data";
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  g_open_ret = fd;
  errno = 0;
  g_write_ret = (long)write(fd, "hello", 5);
  g_errno = errno;
  g_pos = (long)lseek(fd, 0, SEEK_CUR);
  errno = 0;
  g_lseek_ret = (long)lseek(fd, 0, SEEK_SET);
  errno = 0;
  g_read_ret = (long)read(fd, g_buf, 5);
  g_buf_first = (long)(unsigned char)g_buf[0];

  struct stat st;
  memset(&st, 0, sizeof(st));
  errno = 0;
  g_fstat_ret = fstat(fd, &st);
  g_fstat_size = (long)st.st_size;
  g_fstat_mode = (long)(st.st_mode & 07777);

  struct stat st2;
  memset(&st2, 0, sizeof(st2));
  errno = 0;
  g_stat_ret = stat(path, &st2);
  g_stat_size = (long)st2.st_size;
  g_stat_mode = (long)(st2.st_mode & 07777);

  errno = 0;
  g_access_ret = access(path, W_OK);
  errno = 0;
  g_close_ret = close(fd);
  if (g_close_ret == 0) {
    errno = 0;
    g_unlink_ret = unlink(path);
    g_reopen_ret = open(path, O_RDONLY);
    if (g_reopen_ret >= 0)
      close((int)g_reopen_ret);
  } else {
    /* A failed close leaves the descriptor open. DetSim does not model
       unlinking an open virtual object, so stop the namespace probe here. */
    g_unlink_ret = -2000;
    g_reopen_ret = -2000;
  }

  /* unlinkat(AT_REMOVEDIR) is rmdir for the same directory entry; glibc's
     unlink() above uses the plain unlink syscall, so exercise both. */
  g_mkdir_ret = mkdir("/choice-dir", 0700);
  errno = 0;
  g_unlinkat_ret = syscall(SYS_unlinkat, AT_FDCWD, "/choice-dir", AT_REMOVEDIR);
  g_dir_exists = access("/choice-dir", F_OK) == 0 ? 1 : 0;

  for (;;)
    usleep(1000000);
  return 0;
}
