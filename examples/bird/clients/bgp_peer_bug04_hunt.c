#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int write_all(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static void drain_and_close(int fd) {
  if (fd < 0) return;
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  uint8_t tmp[512];
  while (read(fd, tmp, sizeof(tmp)) > 0) {}
  close(fd);
}

static int connect_bird(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(179);
  inet_pton(AF_INET, "192.168.0.1", &dst.sin_addr);
  while (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
    usleep(100000);
  }
  return fd;
}

static int send_open(int fd, uint16_t gr_time, uint32_t llgr_time) {
  uint8_t caps[64];
  size_t clen = 0;
  // Cap 1: MP-BGP IPv4 Unicast
  uint8_t mp[6] = {1, 4, 0, 1, 0, 1};
  memcpy(caps + clen, mp, 6);
  clen += 6;
  // Cap 64: Graceful Restart (F=1 for IPv4 Unicast, R=0)
  uint16_t gr_hdr = (uint16_t)(gr_time & 0x0fff);
  uint8_t gr[8] = {64, 6, (uint8_t)(gr_hdr >> 8), (uint8_t)(gr_hdr & 0xff),
                   0, 1, 1, 0x80};
  memcpy(caps + clen, gr, 8);
  clen += 8;
  // Cap 71: Long-Lived Graceful Restart (F=1 for IPv4 Unicast)
  uint8_t llgr[9] = {71, 7, 0, 1, 1, 0x80,
                     (uint8_t)((llgr_time >> 16) & 0xff),
                     (uint8_t)((llgr_time >> 8) & 0xff),
                     (uint8_t)(llgr_time & 0xff)};
  memcpy(caps + clen, llgr, 9);
  clen += 9;

  uint8_t pkt[128];
  memset(pkt, 0xff, 16);
  uint16_t plen = (uint16_t)(29 + 2 + clen);
  pkt[16] = (uint8_t)(plen >> 8);
  pkt[17] = (uint8_t)(plen & 0xff);
  pkt[18] = 1; // OPEN
  pkt[19] = 4; // version 4
  pkt[20] = (65002 >> 8) & 0xff;
  pkt[21] = 65002 & 0xff;
  pkt[22] = (240 >> 8) & 0xff;
  pkt[23] = 240 & 0xff;
  pkt[24] = 2; pkt[25] = 2; pkt[26] = 2; pkt[27] = 2;
  pkt[28] = (uint8_t)(2 + clen);
  pkt[29] = 2; // Option 2: Capabilities
  pkt[30] = (uint8_t)clen;
  memcpy(pkt + 31, caps, clen);
  return write_all(fd, pkt, plen);
}

static int send_keepalive(int fd) {
  uint8_t ka[19];
  memset(ka, 0xff, 16);
  ka[16] = 0;
  ka[17] = 19;
  ka[18] = 4;
  return write_all(fd, ka, sizeof(ka));
}

static ssize_t wait_read(int fd, uint8_t *buf, size_t len) {
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, -1) <= 0) return -1;
  return read(fd, buf, len);
}

int main(void) {
  uint8_t buf[512];
  int fd = connect_bird();
  if (fd < 0) return 1;

  // RFC 4271 / 4724 / 9494 handshake: OPEN + KEEPALIVE
  if (wait_read(fd, buf, sizeof(buf)) <= 0) { drain_and_close(fd); return 1; }
  if (send_open(fd, 2, 1) < 0) { drain_and_close(fd); return 1; }
  if (wait_read(fd, buf, sizeof(buf)) <= 0) { drain_and_close(fd); return 1; }
  if (send_keepalive(fd) < 0) { drain_and_close(fd); return 1; }

  // Remain established and reactively drain incoming BGP messages.
  // Disconnects and restarts are injected externally by DetSim CrashRestart.
  for (;;) {
    ssize_t n = wait_read(fd, buf, sizeof(buf));
    if (n <= 0) break;
  }
  drain_and_close(fd);
  return 0;
}
