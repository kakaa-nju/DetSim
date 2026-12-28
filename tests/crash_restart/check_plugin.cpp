#include "utils/expr_eval.hpp"

extern "C" {

int check(void)
{
  bool ok0_r = false, ok0_n = false, ok1_a = false;
  int restarted = eval<int>("restarted", 0, &ok0_r);
  int nosync_present = eval<int>("nosync_present", 0, &ok0_n);
  int got_ack = eval<int>("got_ack", 1, &ok1_a);
  if (ok0_r && ok0_n && ok1_a && got_ack == 1 && restarted == 1 &&
      nosync_present == 0)
    return 1; // Power-loss dropped un-fsynced file after ACK!
  return 0;
}

} // extern "C"
