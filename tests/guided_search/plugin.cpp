#include "utils/expr_eval.hpp"
#include <cstdint>

extern "C" {

int check(void)
{
  bool ok_p = false, ok_s = false;
  int phase = eval<int>("phase", 0, &ok_p);
  int secret = eval<int>("secret", 0, &ok_s);
  if (ok_p && ok_s && phase == 4 && secret == 1)
    return 1;
  return 0;
}

uint64_t abstract_state(void)
{
  bool ok_p = false, ok_o = false, ok_s = false;
  uint64_t phase = static_cast<uint64_t>(eval<int>("phase", 0, &ok_p));
  uint64_t ones = static_cast<uint64_t>(eval<int>("ones", 0, &ok_o));
  uint64_t secret = static_cast<uint64_t>(eval<int>("secret", 0, &ok_s));
  if (!ok_p)
    phase = 0;
  if (!ok_o)
    ones = 0;
  if (!ok_s)
    secret = 0;
  return (phase << 16) | (ones << 8) | secret;
}

} // extern "C"
