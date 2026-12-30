#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void write_all(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

int main(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 1;
  struct sockaddr_in dst = {};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(179);
  inet_pton(AF_INET, "192.168.0.1", &dst.sin_addr);

  while (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
    usleep(100000);
  }

  uint8_t buf[512];
  (void)read(fd, buf, sizeof(buf)); // BIRD OPEN

  // Valid BGP OPEN with Capabilities Option (type=2):
  //   Cap 1 (MP-BGP): len=4, AFI=1, res=0, SAFI=1
  //   Cap 69 (ADD-PATH): len=4, AFI=1, SAFI=1, val=0xFF (INVALID per RFC 7911 §4)
  uint8_t caps[12] = {
    1, 4, 0, 1, 0, 1,
    69, 4, 0, 1, 1, 0xff
  };
  uint8_t open_pkt[29 + 2 + sizeof(caps)];
  memset(open_pkt, 0xff, 16);
  uint16_t plen = (uint16_t)sizeof(open_pkt);
  open_pkt[16] = (plen >> 8) & 0xff; open_pkt[17] = plen & 0xff;
  open_pkt[18] = 1; // OPEN
  open_pkt[19] = 4; // ver
  open_pkt[20] = (65002 >> 8) & 0xff; open_pkt[21] = 65002 & 0xff;
  open_pkt[22] = 0; open_pkt[23] = 30;
  open_pkt[24] = 2; open_pkt[25] = 2; open_pkt[26] = 2; open_pkt[27] = 2;
  open_pkt[28] = 2 + sizeof(caps);
  open_pkt[29] = 2; // Option 2: Capabilities
  open_pkt[30] = sizeof(caps);
  memcpy(open_pkt + 31, caps, sizeof(caps));
  write_all(fd, open_pkt, sizeof(open_pkt));

  (void)read(fd, buf, sizeof(buf)); // BIRD KEEPALIVE

  uint8_t ka[19];
  memset(ka, 0xff, 16);
  ka[16] = 0; ka[17] = 19; ka[18] = 4;
  write_all(fd, ka, sizeof(ka));

  (void)read(fd, buf, sizeof(buf)); // BIRD UPDATE
  close(fd);
  return 0;
}
