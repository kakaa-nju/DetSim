#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

volatile int worker_ready = 0;
volatile int worker_done = 0;
volatile int idle_done = 0;
volatile int tcp_done = 0;
volatile int done = 0;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int go_flag = 0;
static int notify_pipe[2] = {-1, -1};

static void *worker_fn(void *arg)
{
  (void)arg;
  pthread_mutex_lock(&mu);
  worker_ready = 1;
  while (!go_flag)
    pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);

  char b = 'w';
  (void)write(notify_pipe[1], &b, 1);
  worker_done = 1;
  return NULL;
}

static void *idle_fn(void *arg)
{
  (void)arg;
  struct timespec ts = {0, 5 * 1000 * 1000}; // 5ms idle poll
  nanosleep(&ts, NULL);
  idle_done = 1;
  return NULL;
}

int main(int argc, char **argv)
{
  int role = (argc > 1) ? atoi(argv[1]) : 0;
  if (pipe(notify_pipe) != 0)
    return 1;

  pthread_t wt, it;
  if (pthread_create(&wt, NULL, worker_fn, NULL) != 0)
    return 2;
  if (pthread_create(&it, NULL, idle_fn, NULL) != 0)
    return 3;

  // Signal worker and wait for internal pipe notification.
  pthread_mutex_lock(&mu);
  go_flag = 1;
  pthread_cond_signal(&cv);
  pthread_mutex_unlock(&mu);

  char b = 0;
  if (read(notify_pipe[0], &b, 1) != 1)
    return 4;

  // Cross-process TCP handshake + ping/pong.
  if (role == 0)
  {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0)
      return 5;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(6000);
    addr.sin_addr.s_addr = inet_addr("192.168.0.1");
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
      return 6;
    if (listen(lfd, 4) != 0)
      return 7;
    int cfd = accept(lfd, NULL, NULL);
    if (cfd < 0)
      return 8;
    char msg[4] = {0};
    if (read(cfd, msg, 2) == 2 && memcmp(msg, "hi", 2) == 0)
    {
      (void)write(cfd, "ok", 2);
      tcp_done = 1;
    }
    close(cfd);
    close(lfd);
  }
  else
  {
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0)
      return 9;
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons(6000);
    peer.sin_addr.s_addr = inet_addr("192.168.0.1");
    if (connect(cfd, (struct sockaddr *)&peer, sizeof(peer)) == 0)
    {
      (void)write(cfd, "hi", 2);
      char reply[4] = {0};
      if (read(cfd, reply, 2) == 2 && memcmp(reply, "ok", 2) == 0)
        tcp_done = 1;
    }
    close(cfd);
  }

  pthread_join(wt, NULL);
  pthread_join(it, NULL);
  close(notify_pipe[0]);
  close(notify_pipe[1]);
  done = 1;
  return 0;
}
