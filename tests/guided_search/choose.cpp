#include "net/emu.h"

#include <cstdlib>
#include <cstring>

extern "C" {

choose_out *choose_read(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice == 0)
    return nullptr; // default read from pipe ('0')
  char *byte = static_cast<char *>(std::malloc(1));
  *byte = '1';
  choose_out *out = new choose_out();
  out->args[1] = byte;
  out->len[1] = 1;
  out->rval = 1;
  return out;
}

} // extern "C"
