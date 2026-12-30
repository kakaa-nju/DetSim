#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int role = (argc > 1) ? atoi(argv[1]) : 0;
    if (role == 0) {
        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        int yes = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(9000);
        inet_pton(AF_INET, "192.168.0.1", &addr.sin_addr);
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) return 1;
        if (listen(lfd, 4) != 0) return 1;
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        if (poll(&pfd, 1, 5000) > 0) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd >= 0) {
                char buf[32] = {0};
                ssize_t n = read(cfd, buf, sizeof(buf) - 1);
                if (n > 0) write(cfd, buf, (size_t)n);
                close(cfd);
            }
        }
        close(lfd);
        return 0;
    } else {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(9000);
        inet_pton(AF_INET, "192.168.0.1", &addr.sin_addr);
        int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        if (rc == 0) {
            write(fd, "ping", 4);
            char buf[32] = {0};
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            if (n == 4 && memcmp(buf, "ping", 4) == 0) {
                printf("PASS:connected_echo\n");
            }
        } else if (errno == ETIMEDOUT) {
            printf("PASS:blackholed_etimedout\n");
        }
        close(fd);
        return 0;
    }
}
