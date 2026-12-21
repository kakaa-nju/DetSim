#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <unistd.h>

static int finish(int code) {
  if (code == 0) {
    write(1, "EVENTFD_OK\n", 11);
  } else {
    char message[] = "EVENTFD_FAIL:00\n";
    message[13] = (char)('0' + code / 10);
    message[14] = (char)('0' + code % 10);
    write(1, message, sizeof(message) - 1);
  }
  return code;
}

static int efd2(unsigned init, int flags) {
  return (int)syscall(SYS_eventfd2, init, flags);
}

int main(void) {
  int fd = efd2(5, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd < 0) return finish(1);
  if (!(fcntl(fd, F_GETFL) & O_NONBLOCK)) return finish(2);
  if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) return finish(3);

  uint64_t value = 0;
  if (read(fd, &value, sizeof(value)) != 8 || value != 5) return finish(4);
  if (read(fd, &value, sizeof(value)) != -1 || errno != EAGAIN)
    return finish(5);
  if (read(fd, &value, 4) != -1 || errno != EINVAL) return finish(6);
  if (write(fd, &value, 4) != -1 || errno != EINVAL) return finish(7);

  value = 3;
  if (write(fd, &value, sizeof(value)) != 8) return finish(8);
  if (read(fd, &value, 8) != 8 || value != 3) return finish(9);
  if (read(fd, &value, 8) != -1 || errno != EAGAIN) return finish(10);

  struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
  if (poll(&pfd, 1, 0) != 0 || pfd.revents != 0) return finish(11);
  pfd.events = POLLOUT;
  if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLOUT)) return finish(12);
  value = 7;
  if (write(fd, &value, sizeof(value)) != 8) return finish(13);
  pfd.events = POLLIN;
  if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLIN)) return finish(14);
  if (read(fd, &value, sizeof(value)) != 8 || value != 7) return finish(15);

  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(fd, &read_set);
  struct timeval timeout = {0, 0};
  if (select(fd + 1, &read_set, NULL, NULL, &timeout) != 0) return finish(16);
  value = 1;
  if (write(fd, &value, sizeof(value)) != 8) return finish(17);
  FD_ZERO(&read_set);
  FD_SET(fd, &read_set);
  timeout = (struct timeval){0, 0};
  if (select(fd + 1, &read_set, NULL, NULL, &timeout) != 1 ||
      !FD_ISSET(fd, &read_set))
    return finish(18);
  if (read(fd, &value, sizeof(value)) != 8 || value != 1) return finish(19);

  int epfd = epoll_create1(EPOLL_CLOEXEC);
  if (epfd < 0) return finish(20);
  struct epoll_event watch = {.events = EPOLLIN, .data.u64 = 0xabc};
  if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &watch) != 0) return finish(21);
  struct epoll_event events[2];
  if (epoll_wait(epfd, events, 2, 0) != 0) return finish(22);
  value = 11;
  if (write(fd, &value, sizeof(value)) != 8) return finish(23);
  if (epoll_wait(epfd, events, 2, 0) != 1 ||
      !(events[0].events & EPOLLIN) || events[0].data.u64 != 0xabc)
    return finish(24);
  if (read(fd, &value, sizeof(value)) != 8 || value != 11) return finish(25);
  if (epoll_wait(epfd, events, 2, 0) != 0) return finish(26);
  if (epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL) != 0) return finish(27);
  if (close(epfd) != 0) return finish(28);

  int sem = efd2(2, EFD_NONBLOCK | EFD_SEMAPHORE);
  if (sem < 0) return finish(29);
  if (read(sem, &value, sizeof(value)) != 8 || value != 1) return finish(30);
  if (read(sem, &value, sizeof(value)) != 8 || value != 1) return finish(31);
  if (read(sem, &value, sizeof(value)) != -1 || errno != EAGAIN)
    return finish(32);
  if (close(sem) != 0) return finish(33);

  int overflow = efd2(0xffffffffU, EFD_NONBLOCK);
  if (overflow < 0) return finish(34);
  const uint64_t initial = 0xffffffffULL;
  uint64_t addition = UINT64_MAX - initial;
  if (write(overflow, &addition, sizeof(addition)) != 8) return finish(35);
  value = 1;
  if (write(overflow, &value, sizeof(value)) != -1 || errno != EAGAIN)
    return finish(36);
  if (read(overflow, &value, sizeof(value)) != 8 || value != UINT64_MAX)
    return finish(37);
  if (close(overflow) != 0) return finish(38);

  int zero = efd2(0, EFD_NONBLOCK);
  if (zero < 0) return finish(39);
  value = UINT64_MAX;
  if (write(zero, &value, sizeof(value)) != -1 || errno != EINVAL)
    return finish(40);
  if (close(zero) != 0) return finish(41);

  int legacy = (int)syscall(SYS_eventfd, 9);
  if (legacy < 0) return finish(42);
  if (!(fcntl(legacy, F_GETFL) & O_NONBLOCK)) {
    // blocking fd: reading the initial value must succeed immediately
  }
  value = 0;
  if (read(legacy, &value, sizeof(value)) != 8 || value != 9) return finish(43);
  if (close(legacy) != 0) return finish(44);

  if (efd2(0, 0x40000000) != -1 || errno != EINVAL) return finish(45);
  if (close(fd) != 0) return finish(46);
  value = 1;
  if (write(fd, &value, sizeof(value)) != -1 || errno != EBADF)
    return finish(47);
  return finish(0);
}
