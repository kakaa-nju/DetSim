#include "monitor.h"
#include "user_plugin.h"
#include <cstdint>
#include <ctime>

// Stateless virtual-time tiers aligned to BIRD BGP timers:
//  0: +0ms
//  1: +1100ms (past 1s connect delay)
//  2: +2500ms (past 2s keepalive / connect retry)
//  3: +6500ms (past 4s GR timer and 6s hold timer)
extern "C" int choose_clock_gettime(int node, int choice,
                                    const struct syscall_info *in,
                                    struct syscall_info *out) {
  (void)node;
  (void)in;
  static const int64_t deltas_ns[4] = {
      0LL,
      1100000000LL,
      2500000000LL,
      6500000000LL,
  };
  if (choice < 0 || choice >= 4) return -1;
  out->rval = deltas_ns[choice];
  return 0;
}
