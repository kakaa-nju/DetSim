/* sys_choice.c - tracee for the system-info and socket choose regression. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

long g_uname_ret = -1000, g_sysname_c = -1000;
long g_rlimit_ret = -1000, g_rlimit_cur = -1000, g_rlimit_max = -1000;
long g_time_ret = -1000, g_time_val = -1000, g_umask_old = -1000;
long g_socket_ret = -1000, g_socket_errno = -1000;
long g_connect_ret = -1000, g_connect_errno = -1000;
long g_clk1_ms = -1000, g_clk2_ms = -1000, g_gtod_ms = -1000;

int main(void)
{
  struct utsname u;
  memset(&u, 0, sizeof(u));
  errno = 0;
  g_uname_ret = uname(&u);
  g_sysname_c = (long)(unsigned char)u.sysname[0];

  struct rlimit rl;
  memset(&rl, 0, sizeof(rl));
  g_rlimit_ret = getrlimit(RLIMIT_NOFILE, &rl);
  g_rlimit_cur = (long)rl.rlim_cur;
  g_rlimit_max = (long)rl.rlim_max;

  time_t t = 42;
  g_time_ret = (long)time(&t);
  g_time_val = (long)t;
  g_umask_old = (long)umask(0077);

  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_port = htons(1);
  address.sin_addr.s_addr = htonl(0x7f000001);
  errno = 0;
  int s = socket(AF_INET, SOCK_STREAM, 0);
  g_socket_ret = s;
  g_socket_errno = errno;
  errno = 0;
  g_connect_ret = connect(s, (struct sockaddr *)&address, sizeof(address));
  g_connect_errno = errno;

  struct timespec ts1 = {0, 0}, ts2 = {0, 0};
  if (clock_gettime(CLOCK_MONOTONIC, &ts1) == 0)
    g_clk1_ms = (long)ts1.tv_sec * 1000L + ts1.tv_nsec / 1000000L;
  if (clock_gettime(CLOCK_MONOTONIC, &ts2) == 0)
    g_clk2_ms = (long)ts2.tv_sec * 1000L + ts2.tv_nsec / 1000000L;
  struct timeval tv = {0, 0};
  if (gettimeofday(&tv, NULL) == 0)
    g_gtod_ms = (long)tv.tv_sec * 1000L + tv.tv_usec / 1000L;

  for (;;)
    usleep(1000000);
  return 0;
}
