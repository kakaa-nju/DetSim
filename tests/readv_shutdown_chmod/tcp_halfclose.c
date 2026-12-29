#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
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

static int run_server(void) {
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(srv >= 0, "srv_socket");
  int one = 1;
  CHECK(setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0, "srv_reuse");

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(18080);
  CHECK(inet_pton(AF_INET, "192.168.0.1", &addr.sin_addr) == 1, "srv_pton");
  CHECK(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0, "srv_bind");
  CHECK(listen(srv, 4) == 0, "srv_listen");

  /* ---- Connection 1: poll + readv + SHUT_WR half-close both directions ---- */
  struct pollfd lpfd = {.fd = srv, .events = POLLIN};
  CHECK(poll(&lpfd, 1, -1) == 1, "srv_poll_accept1");
  int c1 = accept(srv, NULL, NULL);
  CHECK(c1 >= 0, "srv_accept1");

  struct pollfd rpfd = {.fd = c1, .events = POLLIN};
  CHECK(poll(&rpfd, 1, -1) == 1, "srv_poll_readv1");
  char p0[5] = {0}, p1[1] = {0}, p2[6] = {0};
  struct iovec rvec[3] = {{p0, 5}, {p1, 1}, {p2, 6}};
  ssize_t got = readv(c1, rvec, 3);
  CHECK(got == 12, "srv_readv1_len");
  CHECK(memcmp(p0, "hello", 5) == 0 && p1[0] == '-' && memcmp(p2, "world!", 6) == 0,
        "srv_readv1_data");

  /* Wait for client's SHUT_WR FIN */
  struct pollfd pfd = {.fd = c1, .events = POLLIN | POLLRDHUP};
  CHECK(poll(&pfd, 1, -1) == 1, "srv_poll_fin");
  CHECK((pfd.revents & (POLLIN | POLLRDHUP)) == (POLLIN | POLLRDHUP), "srv_poll_rdhup");
  CHECK((pfd.revents & POLLHUP) == 0, "srv_poll_no_hup_yet");
  CHECK(readv(c1, rvec, 3) == 0, "srv_readv1_eof");

  /* Half-closed: server can still write reply */
  CHECK(write(c1, "reply-ok", 8) == 8, "srv_write_reply");

  /* Now server shuts down its write side -> full HUP */
  CHECK(shutdown(c1, SHUT_WR) == 0, "srv_shut_wr");
  CHECK(shutdown(c1, SHUT_WR) == 0, "srv_shut_wr_idempotent");
  struct pollfd pfd2 = {.fd = c1, .events = POLLIN | POLLOUT | POLLRDHUP};
  CHECK(poll(&pfd2, 1, 0) == 1, "srv_poll_full_hup");
  CHECK((pfd2.revents & (POLLIN | POLLOUT | POLLRDHUP | POLLHUP)) ==
        (POLLIN | POLLOUT | POLLRDHUP | POLLHUP), "srv_poll_hup_bits");
  CHECK(close(c1) == 0, "srv_close1");

  /* ---- Connection 2: SHUT_RD discards unread bytes & returns EOF ---- */
  CHECK(poll(&lpfd, 1, -1) == 1, "srv_poll_accept2");
  int c2 = accept(srv, NULL, NULL);
  CHECK(c2 >= 0, "srv_accept2");
  /* Wait until client sends unread data */
  struct pollfd pfd3 = {.fd = c2, .events = POLLIN};
  CHECK(poll(&pfd3, 1, -1) == 1, "srv_poll2_in");
  CHECK(shutdown(c2, SHUT_RD) == 0, "srv_shut_rd");
  struct pollfd pfd4 = {.fd = c2, .events = POLLIN | POLLRDHUP};
  CHECK(poll(&pfd4, 1, 0) == 1, "srv_poll2_rdhup");
  CHECK((pfd4.revents & (POLLIN | POLLRDHUP)) == (POLLIN | POLLRDHUP), "srv_poll2_rdhup_bits");
  CHECK(readv(c2, rvec, 3) == 0, "srv_readv2_eof");
  CHECK(close(c2) == 0, "srv_close2");

  CHECK(close(srv) == 0, "srv_close_listen");
  report("PASS:server_tcp_readv_shutdown\n");
  return 0;
}

static int run_client(void) {
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(18080);
  CHECK(inet_pton(AF_INET, "192.168.0.1", &addr.sin_addr) == 1, "cli_pton");

  /* ---- Connection 1 ---- */
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0, "cli_socket1");
  while (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    CHECK(errno == ECONNREFUSED, "cli_connect1_err");
  }

  struct iovec wvec[2] = {{(void *)"hello-", 6}, {(void *)"world!", 6}};
  CHECK(writev(fd, wvec, 2) == 12, "cli_writev1");
  CHECK(shutdown(fd, SHUT_WR) == 0, "cli_shut_wr");

  /* Subsequent write and writev must return EPIPE */
  errno = 0;
  CHECK(write(fd, "x", 1) == -1 && errno == EPIPE, "cli_write_epipe");
  errno = 0;
  CHECK(writev(fd, wvec, 1) == -1 && errno == EPIPE, "cli_writev_epipe");

  /* Still able to receive server's reply via readv */
  struct pollfd crpfd = {.fd = fd, .events = POLLIN};
  CHECK(poll(&crpfd, 1, -1) == 1, "cli_poll_reply");
  char r0[5] = {0}, r1[3] = {0};
  struct iovec rvec[2] = {{r0, 5}, {r1, 3}};
  CHECK(readv(fd, rvec, 2) == 8, "cli_readv_reply");
  CHECK(memcmp(r0, "reply", 5) == 0 && memcmp(r1, "-ok", 3) == 0, "cli_reply_data");

  /* Wait for server's SHUT_WR FIN -> full HUP on client */
  struct pollfd pfd = {.fd = fd, .events = POLLIN | POLLOUT | POLLRDHUP};
  CHECK(poll(&pfd, 1, -1) == 1, "cli_poll_hup");
  CHECK((pfd.revents & (POLLIN | POLLOUT | POLLRDHUP | POLLHUP)) ==
        (POLLIN | POLLOUT | POLLRDHUP | POLLHUP), "cli_poll_hup_bits");
  CHECK(readv(fd, rvec, 2) == 0, "cli_readv_eof");
  CHECK(close(fd) == 0, "cli_close1");

  /* ---- Connection 2 ---- */
  int fd2 = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd2 >= 0, "cli_socket2");
  CHECK(connect(fd2, (struct sockaddr *)&addr, sizeof(addr)) == 0, "cli_connect2");
  CHECK(write(fd2, "discard-me", 10) == 10, "cli_write2");
  /* Wait for server to close c2 */
  struct pollfd pfd2 = {.fd = fd2, .events = POLLIN | POLLRDHUP};
  CHECK(poll(&pfd2, 1, -1) == 1, "cli_poll2_eof");
  CHECK(close(fd2) == 0, "cli_close2");

  report("PASS:client_tcp_readv_shutdown\n");
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "server") == 0)
    return run_server();
  return run_client();
}
