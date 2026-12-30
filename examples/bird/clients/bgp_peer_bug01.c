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

  // Valid BGP OPEN (ver=4, as=65002, hold=30, id=2.2.2.2, optlen=0)
  uint8_t open_pkt[29];
  memset(open_pkt, 0xff, 16);
  open_pkt[16] = 0; open_pkt[17] = 29; open_pkt[18] = 1;
  open_pkt[19] = 4;
  open_pkt[20] = (65002 >> 8) & 0xff; open_pkt[21] = 65002 & 0xff;
  open_pkt[22] = 0; open_pkt[23] = 30;
  open_pkt[24] = 2; open_pkt[25] = 2; open_pkt[26] = 2; open_pkt[27] = 2;
  open_pkt[28] = 0;
  write_all(fd, open_pkt, sizeof(open_pkt));

  (void)read(fd, buf, sizeof(buf)); // BIRD KEEPALIVE

  uint8_t ka[19];
  memset(ka, 0xff, 16);
  ka[16] = 0; ka[17] = 19; ka[18] = 4;
  write_all(fd, ka, sizeof(ka));

  // Send 21-byte frame with INVALID MARKER (byte 0 = 0x00) + type=3 NOTIFICATION(6,2)
  uint8_t bad[21];
  memset(bad, 0xff, 16);
  bad[0] = 0x00;
  bad[16] = 0; bad[17] = 21; bad[18] = 3; bad[19] = 6; bad[20] = 2;
  write_all(fd, bad, sizeof(bad));

  (void)read(fd, buf, sizeof(buf));
  close(fd);
  return 0;
}
