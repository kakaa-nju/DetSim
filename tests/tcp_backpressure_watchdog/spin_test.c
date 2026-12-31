#include <unistd.h>

int main(void) {
  const char msg[] = "spinning\n";
  (void)write(2, msg, sizeof(msg) - 1);
  volatile int x = 1;
  while (x) {}
  return 0;
}
