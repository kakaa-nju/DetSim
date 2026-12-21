#define _GNU_SOURCE
#include <errno.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(void) {
  struct utsname info;
  if (uname(&info) != 0) return 1;
  if (strcmp(info.sysname, "Linux") != 0) return 2;
  if (strcmp(info.nodename, "detsim") != 0) return 3;
  if (strcmp(info.release, "6.8.0-detsim") != 0) return 4;
  if (strcmp(info.version, "#1 SMP PREEMPT_DYNAMIC") != 0) return 5;
  if (strcmp(info.machine, "x86_64") != 0) return 6;
  if (strcmp(info.domainname, "(none)") != 0) return 7;
  errno = 0;
  if (uname((struct utsname *)1) != -1 || errno != EFAULT) return 8;
  write(1, "UNAME_OK\n", 9);
  return 0;
}
