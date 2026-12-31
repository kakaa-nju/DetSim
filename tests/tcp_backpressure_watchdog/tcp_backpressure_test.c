#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int run_server(void) {
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) return 1;
  int one = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  int rcvbuf = 256;
  setsockopt(lfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(19001);
  inet_pton(AF_INET, "10.0.0.2", &sa.sin_addr);
  if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) return 2;
  if (listen(lfd, 4) < 0) return 3;

  int cfd = accept(lfd, NULL, NULL);
  if (cfd < 0) return 4;

  // Pause before reading so client fills the 256-byte buffer and hits EAGAIN
  poll(NULL, 0, 200);

  uint8_t buf[1024];
  size_t total = 0;
  while (total < 512) {
    ssize_t n = read(cfd, buf, sizeof(buf));
    if (n <= 0) break;
    total += (size_t)n;
  }
  close(cfd);
  close(lfd);
  fprintf(stderr, "[srv] read total=%zu\n", total);
  return (total == 512) ? 0 : 5;
}

static int run_client(void) {
  // Wait briefly for server to listen
  poll(NULL, 0, 50);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 10;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(19001);
  inet_pton(AF_INET, "10.0.0.2", &sa.sin_addr);
  if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) return 11;

  int fl = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);

  uint8_t data[512];
  memset(data, 'A', sizeof(data));

  // First write of 512 bytes must be clamped to peer's 256-byte SO_RCVBUF
  ssize_t n1 = write(fd, data, 512);
  if (n1 != 256) {
    fprintf(stderr, "[cli] FAIL: expected partial write 256, got %zd\n", n1);
    return 12;
  }

  // Second write while buffer is full must fail with EAGAIN
  errno = 0;
  ssize_t n2 = write(fd, data + 256, 256);
  if (!(n2 < 0 && errno == EAGAIN)) {
    fprintf(stderr, "[cli] FAIL: expected EAGAIN, got %zd errno=%d\n", n2, errno);
    return 13;
  }

  // poll(POLLOUT, 0) must report not writable while buffer is full
  struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
  if (poll(&pfd, 1, 0) != 0) {
    fprintf(stderr, "[cli] FAIL: expected POLLOUT not ready while full\n");
    return 14;
  }

  // Wait for POLLOUT after server drains the buffer
  if (poll(&pfd, 1, 5000) <= 0 || !(pfd.revents & POLLOUT)) {
    fprintf(stderr, "[cli] FAIL: expected POLLOUT wakeup after peer drain\n");
    return 15;
  }

  ssize_t n3 = write(fd, data + 256, 256);
  if (n3 != 256) {
    fprintf(stderr, "[cli] FAIL: expected remaining 256 bytes, got %zd\n", n3);
    return 16;
  }

  close(fd);
  fprintf(stderr, "[cli] TCP_BACKPRESSURE_OK\n");
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "server") == 0)
    return run_server();
  return run_client();
}
