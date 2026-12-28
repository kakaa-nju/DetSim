#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

volatile int sync_ok = 0;
volatile int nosync_present = 0;
volatile int restarted = 0;
volatile int sent_ack = 0;
volatile int got_ack = 0;
volatile int saw_eof = 0;
volatile int done = 0;

static void *mt_helper(void *arg)
{
  (void)arg;
  pause();
  return NULL;
}

static void run_node0(int spawn_thread)
{
  struct stat st;
  if (stat("/data/sync.dat", &st) == 0)
    sync_ok = 1;
  if (stat("/data/nosync.dat", &st) == 0)
    nosync_present = 1;

  if (sync_ok)
  {
    restarted = 1;
    done = 1;
    return;
  }

  (void)mkdir("/data", 0755);

  int sfd = open("/data/sync.dat", O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (sfd >= 0)
  {
    (void)write(sfd, "SYNC", 4);
    (void)fsync(sfd);
    close(sfd);
  }

  int nfd = open("/data/nosync.dat", O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (nfd >= 0)
  {
    (void)write(nfd, "NOSYNC", 6);
    /* Intentionally no fsync() */
    close(nfd);
  }

  if (spawn_thread)
  {
    pthread_t th;
    (void)pthread_create(&th, NULL, mt_helper, NULL);
  }

  int cfd = socket(AF_INET, SOCK_STREAM, 0);
  if (cfd >= 0)
  {
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons(7000);
    peer.sin_addr.s_addr = inet_addr("192.168.0.2");
    if (connect(cfd, (struct sockaddr *)&peer, sizeof(peer)) == 0)
    {
      (void)write(cfd, "ACK", 3);
      sent_ack = 1;
      char buf[8];
      (void)read(cfd, buf, sizeof(buf));
    }
    close(cfd);
  }
  done = 1;
}

static void run_node1(void)
{
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0)
    return;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(7000);
  addr.sin_addr.s_addr = inet_addr("192.168.0.2");
  if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    return;
  if (listen(lfd, 4) != 0)
    return;
  int cfd = accept(lfd, NULL, NULL);
  if (cfd >= 0)
  {
    char msg[8] = {0};
    ssize_t n = read(cfd, msg, 3);
    if (n == 3 && memcmp(msg, "ACK", 3) == 0)
    {
      got_ack = 1;
      ssize_t e = read(cfd, msg, sizeof(msg));
      if (e == 0)
        saw_eof = 1;
    }
    close(cfd);
  }
  close(lfd);
  done = 1;
}

int main(int argc, char **argv)
{
  int role = (argc > 1) ? atoi(argv[1]) : 0;
  int spawn_thread = (argc > 2) ? atoi(argv[2]) : 0;
  if (role == 0)
    run_node0(spawn_thread);
  else
    run_node1();
  return 0;
}
