#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int send_all(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

static int recv_exact(int fd, void *buf, size_t len) {
  uint8_t *p = (uint8_t *)buf;
  while (len > 0) {
    ssize_t n = read(fd, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return 0;
    p += n;
    len -= (size_t)n;
  }
  return 1;
}

static int recv_bgp_msg(int fd, uint8_t *type_out, uint8_t *body, size_t body_cap, size_t *body_len) {
  uint8_t hdr[19];
  int r = recv_exact(fd, hdr, 19);
  if (r <= 0) return r;
  uint16_t len = (uint16_t)((hdr[16] << 8) | hdr[17]);
  *type_out = hdr[18];
  size_t blen = (len >= 19) ? (size_t)(len - 19) : 0;
  if (blen > body_cap) return -1;
  if (blen > 0 && recv_exact(fd, body, blen) <= 0) return 0;
  *body_len = blen;
  return 1;
}

static int send_open(int fd, uint16_t asn, uint16_t hold_time, uint32_t router_id_be, uint16_t gr_time) {
  // Capabilities: MP IPv4 (1), Route Refresh (2), Enhanced RR (70), GR (64) with IPv4 AF, AS4 (65)
  uint8_t caps[] = {
    1, 4, 0, 1, 0, 1,                        // MP-BGP IPv4 unicast
    2, 0,                                    // Route Refresh
    70, 0,                                   // Enhanced Route Refresh
    64, 6, (uint8_t)((gr_time >> 8) & 0x0f), (uint8_t)(gr_time & 0xff),
           0, 1, 1, 0x80,                    // GR: IPv4 unicast, F=1
    65, 4, 0, 0, (uint8_t)(asn >> 8), (uint8_t)(asn & 0xff), // AS4
  };
  uint8_t opt_len = (uint8_t)(2 + sizeof(caps));
  uint16_t total_len = (uint16_t)(19 + 10 + opt_len);
  uint8_t buf[128];
  memset(buf, 0xff, 16);
  buf[16] = (uint8_t)(total_len >> 8);
  buf[17] = (uint8_t)(total_len & 0xff);
  buf[18] = 1; // OPEN
  buf[19] = 4; // version
  buf[20] = (uint8_t)(asn >> 8);
  buf[21] = (uint8_t)(asn & 0xff);
  buf[22] = (uint8_t)(hold_time >> 8);
  buf[23] = (uint8_t)(hold_time & 0xff);
  memcpy(buf + 24, &router_id_be, 4);
  buf[28] = opt_len;
  buf[29] = 2; // Capability optional param
  buf[30] = (uint8_t)sizeof(caps);
  memcpy(buf + 31, caps, sizeof(caps));
  return send_all(fd, buf, total_len);
}

static int send_keepalive(int fd) {
  uint8_t buf[19];
  memset(buf, 0xff, 16);
  buf[16] = 0; buf[17] = 19; buf[18] = 4;
  return send_all(fd, buf, 19);
}

static int send_update_route(int fd, uint32_t asn, uint32_t nexthop_be) {
  // Announce 10.10.0.0/24 with ORIGIN=IGP, AS_PATH=[asn] (4-byte), NEXT_HOP=nexthop_be
  uint8_t attrs[] = {
    0x40, 1, 1, 0,                           // ORIGIN: IGP
    0x40, 2, 6, 2, 1,                        // AS_PATH: AS_SEQUENCE len=1 (4-byte)
      (uint8_t)(asn >> 24), (uint8_t)(asn >> 16), (uint8_t)(asn >> 8), (uint8_t)(asn & 0xff),
    0x40, 3, 4, 0, 0, 0, 0,                  // NEXT_HOP (filled below)
  };
  memcpy(attrs + sizeof(attrs) - 4, &nexthop_be, 4);
  uint8_t nlri[] = { 24, 10, 10, 0 }; // 10.10.0.0/24
  uint16_t total = (uint16_t)(19 + 2 + 2 + sizeof(attrs) + sizeof(nlri));
  uint8_t buf[128];
  memset(buf, 0xff, 16);
  buf[16] = (uint8_t)(total >> 8);
  buf[17] = (uint8_t)(total & 0xff);
  buf[18] = 2; // UPDATE
  buf[19] = 0; buf[20] = 0; // withdrawn = 0
  buf[21] = (uint8_t)(sizeof(attrs) >> 8);
  buf[22] = (uint8_t)(sizeof(attrs) & 0xff);
  memcpy(buf + 23, attrs, sizeof(attrs));
  memcpy(buf + 23 + sizeof(attrs), nlri, sizeof(nlri));
  return send_all(fd, buf, total);
}

static int send_eor(int fd) {
  uint8_t buf[23];
  memset(buf, 0xff, 16);
  buf[16] = 0; buf[17] = 23; buf[18] = 2;
  buf[19] = 0; buf[20] = 0; buf[21] = 0; buf[22] = 0;
  return send_all(fd, buf, 23);
}

int main(int argc, char **argv) {
  if (argc < 5) {
    fprintf(stderr, "Usage: %s <bind_ip> <port> <asn> <gr_time> [hold_before_close_ms]\n", argv[0]);
    return 1;
  }
  const char *bind_ip = argv[1];
  int port = atoi(argv[2]);
  uint16_t asn = (uint16_t)atoi(argv[3]);
  uint16_t gr_time = (uint16_t)atoi(argv[4]);
  int hold_ms = (argc > 5) ? atoi(argv[5]) : 500;
  pid_t rpki_pid = (argc > 6) ? (pid_t)atoi(argv[6]) : 0;
  int sig_after_close_ms = (argc > 7) ? atoi(argv[7]) : 998;

  struct in_addr ip;
  inet_pton(AF_INET, bind_ip, &ip);

  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) { perror("socket"); return 1; }
  int one = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  sa.sin_addr = ip;
  if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
  if (listen(lfd, 8) < 0) { perror("listen"); return 1; }
  fprintf(stderr, "[bgp_peer_bug05] listening on %s:%d (AS%u, gr_time=%u)\n", bind_ip, port, asn, gr_time);

  // Session 1: establish and then drop TCP to trigger GR on BIRD
  int fd1 = accept(lfd, NULL, NULL);
  if (fd1 < 0) { perror("accept1"); return 1; }
  uint8_t type = 0, body[512];
  size_t blen = 0;
  if (recv_bgp_msg(fd1, &type, body, sizeof(body), &blen) <= 0 || type != 1) {
    for (;;) poll(NULL, 0, 60000);
  }
  send_open(fd1, asn, 30, ip.s_addr, gr_time);
  send_keepalive(fd1);
  if (recv_bgp_msg(fd1, &type, body, sizeof(body), &blen) <= 0) {
    for (;;) poll(NULL, 0, 60000);
  }
  send_update_route(fd1, asn, ip.s_addr);
  send_eor(fd1);
  fprintf(stderr, "[bgp_peer_bug05] Session 1 established, sleeping %dms before crash-close\n", hold_ms);
  // Drain any incoming BGP messages (e.g. End-of-RIB) during hold_ms so close(fd1) has no unread TCP data
  struct timespec ts_hold;
  clock_gettime(CLOCK_MONOTONIC, &ts_hold);
  for (;;) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long el = (now.tv_sec - ts_hold.tv_sec) * 1000L + (now.tv_nsec - ts_hold.tv_nsec) / 1000000L;
    if (el >= hold_ms) break;
    struct pollfd pfd = { .fd = fd1, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, (int)(hold_ms - el)) > 0 && (pfd.revents & POLLIN)) {
      uint8_t sink[512];
      if (read(fd1, sink, sizeof(sink)) <= 0) break;
    }
  }
  close(fd1);
  struct timespec ts_close;
  clock_gettime(CLOCK_MONOTONIC, &ts_close);
  fprintf(stderr, "[bgp_peer_bug05] Session 1 closed (BIRD enters GR CS_START)\n");

  // Session 2: accept BIRD's reconnect so BIRD enters BS_OPENSENT, while firing SIGUSR1 at exact offset
  int fd2 = -1;
  int sig_sent = (rpki_pid <= 0);
  while (fd2 < 0 || !sig_sent) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - ts_close.tv_sec) * 1000L + (now.tv_nsec - ts_close.tv_nsec) / 1000000L;
    if (!sig_sent && elapsed_ms >= sig_after_close_ms) {
      kill(rpki_pid, SIGUSR1);
      sig_sent = 1;
      fprintf(stderr, "[bgp_peer_bug05] sent SIGUSR1 to rpki_pid=%d at +%ldms\n", (int)rpki_pid, elapsed_ms);
    }
    if (fd2 < 0) {
      int wait_ms = sig_sent ? 5000 : (int)(sig_after_close_ms - elapsed_ms);
      if (wait_ms < 0) wait_ms = 0;
      struct pollfd pfd = { .fd = lfd, .events = POLLIN, .revents = 0 };
      if (poll(&pfd, 1, wait_ms) > 0 && (pfd.revents & POLLIN)) {
        fd2 = accept(lfd, NULL, NULL);
        if (fd2 >= 0 && recv_bgp_msg(fd2, &type, body, sizeof(body), &blen) > 0) {
          fprintf(stderr, "[bgp_peer_bug05] Session 2 accepted & got OPEN (BIRD is in BS_OPENSENT)\n");
        }
      }
    } else if (!sig_sent) {
      int rem = (int)(sig_after_close_ms - elapsed_ms);
      if (rem > 0) poll(NULL, 0, rem);
    }
  }
  // Wait for BIRD to send NOTIFICATION or close
  for (;;) {
    int r = recv_bgp_msg(fd2, &type, body, sizeof(body), &blen);
    if (r <= 0) break;
    fprintf(stderr, "[bgp_peer_bug05] Session 2 rx type=%u len=%zu\n", type, blen);
  }
  close(fd2);
  // Stay alive cleanly without exiting with unread listening socket data
  for (;;) poll(NULL, 0, 60000);
  close(lfd);
  return 0;
}
