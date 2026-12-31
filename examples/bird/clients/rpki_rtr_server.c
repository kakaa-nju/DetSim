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

static void put_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)(v & 0xff);
}

static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)((v >> 16) & 0xff);
  p[2] = (uint8_t)((v >> 8) & 0xff);
  p[3] = (uint8_t)(v & 0xff);
}

static int send_sync_response(int fd, uint8_t ver, uint16_t sid, uint32_t serial,
                              uint32_t prefix_be, uint32_t asn) {
  // Coalesce Cache Response (8) + IPv4 Prefix (20) + End of Data (12 or 24) into one write()
  // to avoid 40ms TCP Nagle / delayed-ACK jitter.
  uint8_t buf[52] = {0};
  size_t off = 0;
  // Cache Response
  buf[off + 0] = ver; buf[off + 1] = 3;
  put_be16(buf + off + 2, sid);
  put_be32(buf + off + 4, 8);
  off += 8;
  // IPv4 Prefix
  buf[off + 0] = ver; buf[off + 1] = 4;
  put_be16(buf + off + 2, 0);
  put_be32(buf + off + 4, 20);
  buf[off + 8] = 1; buf[off + 9] = 24; buf[off + 10] = 24; buf[off + 11] = 0;
  memcpy(buf + off + 12, &prefix_be, 4);
  put_be32(buf + off + 16, asn);
  off += 20;
  // End of Data
  size_t eod_len = (ver == 0) ? 12 : 24;
  buf[off + 0] = ver; buf[off + 1] = 7;
  put_be16(buf + off + 2, sid);
  put_be32(buf + off + 4, (uint32_t)eod_len);
  put_be32(buf + off + 8, serial);
  if (ver > 0) {
    put_be32(buf + off + 12, 3600);
    put_be32(buf + off + 16, 600);
    put_be32(buf + off + 20, 7200);
  }
  off += eod_len;
  return send_all(fd, buf, off);
}

static int send_serial_notify(int fd, uint8_t ver, uint16_t sid, uint32_t serial) {
  uint8_t pdu[12] = {0};
  pdu[0] = ver;
  pdu[1] = 0; // SERIAL_NOTIFY
  put_be16(pdu + 2, sid);
  put_be32(pdu + 4, 12);
  put_be32(pdu + 8, serial);
  return send_all(fd, pdu, sizeof(pdu));
}

static volatile sig_atomic_t got_usr1 = 0;
static void on_usr1(int sig) { (void)sig; got_usr1 = 1; }

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "Usage: %s <bind_ip> <port> [notify_delay_ms] [notify_period_ms]\n", argv[0]);
    return 1;
  }
  const char *bind_ip = argv[1];
  int port = atoi(argv[2]);
  int notify_delay_ms = (argc > 3) ? atoi(argv[3]) : 2000;
  int notify_period_ms = (argc > 4) ? atoi(argv[4]) : 0;
  struct sigaction sact;
  memset(&sact, 0, sizeof(sact));
  sact.sa_handler = on_usr1;
  sact.sa_flags = 0; // no SA_RESTART so poll() returns EINTR immediately
  sigaction(SIGUSR1, &sact, NULL);

  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) { perror("socket"); return 1; }
  int one = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  inet_pton(AF_INET, bind_ip, &sa.sin_addr);
  if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
  if (listen(lfd, 8) < 0) { perror("listen"); return 1; }
  fprintf(stderr, "[rpki_rtr] listening on %s:%d (delay=%dms period=%dms)\n",
          bind_ip, port, notify_delay_ms, notify_period_ms);

  int cfd = accept(lfd, NULL, NULL);
  if (cfd < 0) { perror("accept"); return 1; }
  fprintf(stderr, "[rpki_rtr] client connected\n");

  uint16_t sid = 1;
  uint32_t serial = 1;
  uint8_t ver = 1;
  int synced = 0;
  int next_timeout = -1;

  for (;;) {
    struct pollfd pfd = { .fd = cfd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, next_timeout);
    if (pr < 0) {
      if (errno == EINTR) {
        if (got_usr1) {
          got_usr1 = 0;
          serial++;
          fprintf(stderr, "[rpki_rtr] SIGUSR1 -> sending Serial Notify (serial=%u)\n", serial);
          if (send_serial_notify(cfd, ver, sid, serial) < 0) break;
        }
        continue;
      }
      perror("poll");
      break;
    }
    if (pr == 0) {
      // Timeout: send Serial Notify to push an incremental ROA update
      serial++;
      fprintf(stderr, "[rpki_rtr] sending Serial Notify (serial=%u)\n", serial);
      if (send_serial_notify(cfd, ver, sid, serial) < 0) break;
      next_timeout = (notify_period_ms > 0) ? notify_period_ms : -1;
      continue;
    }
    if (pfd.revents & POLLIN) {
      uint8_t hdr[8];
      int r = recv_exact(cfd, hdr, 8);
      if (r <= 0) break;
      uint8_t pver = hdr[0];
      uint8_t ptype = hdr[1];
      uint32_t plen = ((uint32_t)hdr[4] << 24) | ((uint32_t)hdr[5] << 16) |
                      ((uint32_t)hdr[6] << 8) | (uint32_t)hdr[7];
      if (plen > 8) {
        uint8_t rest[256];
        size_t rem = plen - 8;
        while (rem > 0) {
          size_t chunk = rem > sizeof(rest) ? sizeof(rest) : rem;
          if (recv_exact(cfd, rest, chunk) <= 0) { for (;;) poll(NULL, 0, 60000); }
          rem -= chunk;
        }
      }
      ver = (pver <= 1) ? pver : 1;
      if (ptype == 2) { // RESET_QUERY
        fprintf(stderr, "[rpki_rtr] got Reset Query (ver=%u), sending initial ROA serial=%u\n", pver, serial);
        struct in_addr pfx;
        inet_pton(AF_INET, "10.10.0.0", &pfx);
        if (send_sync_response(cfd, ver, sid, serial, pfx.s_addr, 65002) < 0) break;
        if (!synced) {
          synced = 1;
          next_timeout = (notify_delay_ms >= 0) ? notify_delay_ms : -1;
        }
      } else if (ptype == 1) { // SERIAL_QUERY
        fprintf(stderr, "[rpki_rtr] got Serial Query (ver=%u), sending ROA update serial=%u\n", pver, serial);
        char ipbuf[32];
        snprintf(ipbuf, sizeof(ipbuf), "10.20.%u.0", serial & 0xff);
        struct in_addr pfx;
        inet_pton(AF_INET, ipbuf, &pfx);
        if (send_sync_response(cfd, ver, sid, serial, pfx.s_addr, 65002) < 0) break;
      }
    }
  }
  close(cfd);
  for (;;) poll(NULL, 0, 60000);
  close(lfd);
  return 0;
}
