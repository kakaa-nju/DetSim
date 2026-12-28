#include <sys/syscall.h>
#include <unistd.h>

volatile int phase = 0;
volatile int ones = 0;
volatile int secret = 0;
volatile int done = 0;

int main(void)
{
  int fds[2];
  char buf[4] = {'0', '0', '0', '0'};
  if (pipe(fds) != 0)
    return 1;
  if (write(fds[1], buf, 4) != 4)
    return 2;

  for (int i = 0; i < 4; i++)
  {
    (void)syscall(SYS_getpid);
    char c = '0';
    ssize_t r = read(fds[0], &c, 1);
    if (r == 1 && c == '1')
      ones++;
    phase = i + 1;
    if (phase == 4 && ones >= 2)
      secret = 1;
  }

  done = 1;
  close(fds[0]);
  close(fds[1]);
  return 0;
}
