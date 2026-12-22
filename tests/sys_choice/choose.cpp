/* choose.cpp - outcome handlers for the system-info/socket choose regression.
 *
 * Choice 0 keeps DetSim's default model.  Choice 1 replaces the whole result:
 * a synthesized utsname/rlimit/time, a previous-umask value, or an injected
 * socket/connect errno.
 */
#include "net/emu.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <time.h>

extern "C" {

static choose_out *make_errno(int error)
{
  choose_out *out = new choose_out();
  out->rval = -error;
  return out;
}

choose_out *choose_uname(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  struct utsname *value = static_cast<struct utsname *>(std::malloc(sizeof(*value)));
  std::memset(value, 0, sizeof(*value));
  std::strcpy(value->sysname, "ChoiceOS");
  choose_out *out = new choose_out();
  out->args[0] = value;
  out->len[0] = static_cast<int>(sizeof(*value));
  out->rval = 0;
  return out;
}

choose_out *choose_prlimit64(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  struct rlimit *value = static_cast<struct rlimit *>(std::malloc(sizeof(*value)));
  value->rlim_cur = 555;
  value->rlim_max = 666;
  choose_out *out = new choose_out();
  out->args[3] = value;
  out->len[3] = static_cast<int>(sizeof(*value));
  out->rval = 0;
  return out;
}

choose_out *choose_time(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  time_t *value = static_cast<time_t *>(std::malloc(sizeof(*value)));
  *value = 12345;
  choose_out *out = new choose_out();
  out->args[0] = value;
  out->len[0] = static_cast<int>(sizeof(*value));
  out->rval = 12345;
  return out;
}

choose_out *choose_umask(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  choose_out *out = new choose_out();
  out->rval = 0123;
  return out;
}

choose_out *choose_socket(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EMFILE) : nullptr;
}

choose_out *choose_connect(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(ENETUNREACH) : nullptr;
}

} // extern "C"
