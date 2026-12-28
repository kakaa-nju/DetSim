#include <errno.h>
#include <unistd.h>

volatile int target_err = 0;
volatile int ignored_err = 0;
volatile int faults_seen = 0;
volatile int target_calls = 0;
volatile int ignored_calls = 0;
volatile int done = 0;

__attribute__((noinline))
static ssize_t helper_target(int fd, char *buf)
{
  ssize_t r = read(fd, buf, 1);
  target_calls++;
  if (r < 0)
  {
    target_err = errno;
    faults_seen++;
  }
  return r;
}

__attribute__((noinline))
static ssize_t helper_ignored(int fd, char *buf)
{
  ssize_t r = read(fd, buf, 1);
  ignored_calls++;
  if (r < 0)
  {
    ignored_err = errno;
    faults_seen++;
  }
  return r;
}

int main(void)
{
  int fds[2];
  char c = 0;
  if (pipe(fds) != 0)
    return 1;
  if (write(fds[1], "abcd", 4) != 4)
    return 2;

  (void)helper_ignored(fds[0], &c);
  (void)helper_target(fds[0], &c);
  (void)helper_target(fds[0], &c);
  done = 1;

  close(fds[0]);
  close(fds[1]);
  return 0;
}
