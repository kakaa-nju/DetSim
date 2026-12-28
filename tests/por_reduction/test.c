#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

volatile int local_count = 0;
volatile int got_msg = 0;
volatile int done = 0;

static void do_local_work(void)
{
  struct utsname u;
  struct rlimit rl;
  for (int i = 0; i < 2; i++)
  {
    (void)syscall(SYS_getpid);
    (void)syscall(SYS_gettid);
    (void)uname(&u);
    (void)getrlimit(RLIMIT_NOFILE, &rl);
    local_count += 4;
  }
}

int main(int argc, char **argv)
{
  int role = (argc > 1) ? atoi(argv[1]) : 0;

  do_local_work();

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return 1;

  struct sockaddr_in local_addr;
  memset(&local_addr, 0, sizeof(local_addr));
  local_addr.sin_family = AF_INET;
  local_addr.sin_port = htons(5000);
  local_addr.sin_addr.s_addr =
      inet_addr(role == 0 ? "192.168.0.1" : "192.168.0.2");

  if (bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) != 0)
  {
    close(fd);
    return 2;
  }

  if (role == 0)
  {
    struct sockaddr_in peer_addr;
    memset(&peer_addr, 0, sizeof(peer_addr));
    peer_addr.sin_family = AF_INET;
    peer_addr.sin_port = htons(5000);
    peer_addr.sin_addr.s_addr = inet_addr("192.168.0.2");
    const char *msg = "ping";
    (void)sendto(fd, msg, 4, 0, (struct sockaddr *)&peer_addr,
                 sizeof(peer_addr));
  }
  else
  {
    char buf[16];
    memset(buf, 0, sizeof(buf));
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from,
                         &fromlen);
    if (n == 4 && memcmp(buf, "ping", 4) == 0)
      got_msg = 1;
  }

  do_local_work();
  done = 1;
  close(fd);
  return 0;
}
