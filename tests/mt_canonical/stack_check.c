#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>

static void *fn(void *arg)
{
  size_t *out = (size_t *)arg;
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0)
  {
    pthread_attr_getstacksize(&attr, out);
    pthread_attr_destroy(&attr);
  }
  return NULL;
}

int main(void)
{
  size_t stack_sz = 0;
  pthread_t t;
  if (pthread_create(&t, NULL, fn, &stack_sz) != 0)
    return 1;
  pthread_join(t, NULL);
  printf("%zu\n", stack_sz);
  return 0;
}
