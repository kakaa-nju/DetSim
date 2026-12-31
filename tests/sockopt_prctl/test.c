#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    int v = 1, out = 0;
    socklen_t len = sizeof(out);

    assert(setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &v, sizeof(v)) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &out, &len) == 0 && out == 1);

    assert(setsockopt(fd, SOL_SOCKET, SO_DONTROUTE, &v, sizeof(v)) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_DONTROUTE, &out, &len) == 0 && out == 1);

    assert(setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof(v)) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_BROADCAST, &out, &len) == 0 && out == 1);

    int buf = 65536;
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf)) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &out, &len) == 0 && out == 65536);

    assert(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf)) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &out, &len) == 0 && out == 65536);

    const char *dev = "eth0";
    assert(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev) + 1) == 0);

    int ttl = 255;
    assert(setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) == 0);
    assert(getsockopt(fd, IPPROTO_IP, IP_TTL, &out, &len) == 0 && out == 255);

    int tos = 192;
    assert(setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) == 0);
    assert(getsockopt(fd, IPPROTO_IP, IP_TOS, &out, &len) == 0 && out == 192);

    int minttl = 1;
    assert(setsockopt(fd, IPPROTO_IP, IP_MINTTL, &minttl, sizeof(minttl)) == 0);
    assert(getsockopt(fd, IPPROTO_IP, IP_MINTTL, &out, &len) == 0 && out == 1);

    int bad_ttl = 300;
    assert(setsockopt(fd, IPPROTO_IP, IP_TTL, &bad_ttl, sizeof(bad_ttl)) == -1 && errno == EINVAL);

    assert(prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0) == 0);
    assert(prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0) == 0);

    close(fd);
    printf("SOCKOPT_PRCTL_PASS\n");
    return 0;
}
