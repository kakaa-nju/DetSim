#include "net/emu.h"

#include <cerrno>

extern "C" {

choose_out *choose_read(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice == 0)
    return nullptr; // default read result (success)
  choose_out *out = new choose_out();
  out->rval = -EIO;
  return out;
}

} // extern "C"
