#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>

__attribute__((constructor))
static void detsim_set_default_stack(void)
{
  long kb = 128;
  const char *env = getenv("DETSIM_THREAD_STACK_KB");
  if (env && *env)
  {
    char *end = NULL;
    long parsed = strtol(env, &end, 10);
    if (end && *end == '\0' && parsed > 0)
      kb = parsed;
  }
  if (kb < 32)
    kb = 32;
  if (kb > 8192)
    kb = 8192;

  pthread_attr_t attr;
  if (pthread_attr_init(&attr) == 0)
  {
    if (pthread_attr_setstacksize(&attr, (size_t)kb * 1024u) == 0)
      (void)pthread_setattr_default_np(&attr);
    (void)pthread_attr_destroy(&attr);
  }
}
