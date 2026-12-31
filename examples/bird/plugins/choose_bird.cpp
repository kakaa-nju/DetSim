#include "net/emu.h"
#include <cstdint>
#include <cstdlib>
#include <ctime>

namespace {

struct timespec add_ms(struct timeval tv, long ms) {
  int64_t total_ns = static_cast<int64_t>(tv.tv_usec) * 1000LL +
                     static_cast<int64_t>(ms % 1000) * 1000000LL;
  struct timespec ts {};
  ts.tv_sec = tv.tv_sec + ms / 1000 + total_ns / 1000000000LL;
  ts.tv_nsec = total_ns % 1000000000LL;
  if (ts.tv_nsec < 0) {
    ts.tv_nsec += 1000000000LL;
    ts.tv_sec -= 1;
  }
  return ts;
}

} // namespace

// Stateless virtual-time tiers aligned to BIRD BGP GR/LLGR timers:
//  0: +0 ms
//  1: +1050 ms (crosses 1s LLGR stale_timer)
//  2: +2050 ms (crosses 2s gr_timer)
//  3: +4100 ms (crosses 4s gr_timer)
extern "C" choose_out *choose_clock_gettime(int pid, int choice,
                                            const choose_in &in) {
  (void)pid;
  static const long deltas_ms[4] = {0L, 1050L, 2050L, 4100L};
  if (choice < 0 || choice >= 4) return nullptr;

  auto *ts = static_cast<struct timespec *>(std::malloc(sizeof(struct timespec)));
  if (!ts) return nullptr;
  *ts = add_ms(in.gettimeofday_now, deltas_ms[choice]);

  auto *out = new choose_out();
  out->args[1] = ts;
  out->len[1] = static_cast<int>(sizeof(*ts));
  out->rval = 0;
  return out;
}
