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

choose_out *choose_clock_gettime(int pid, int choice, const choose_in &in)
{
  (void)pid;
  if (choice != 1)
    return nullptr;
  // Advance once from the initial clock origin (1.000s) by +500ms; subsequent
  // calls return nullptr so the test verifies the default clock stays at 1.500s.
  if (in.gettimeofday_now.tv_sec != 1 || in.gettimeofday_now.tv_usec != 0)
    return nullptr;
  struct timespec *value = static_cast<struct timespec *>(std::malloc(sizeof(*value)));
  value->tv_sec = in.gettimeofday_now.tv_sec;
  value->tv_nsec = in.gettimeofday_now.tv_usec * 1000L + 500000000L;
  if (value->tv_nsec >= 1000000000L)
  {
    value->tv_sec += 1;
    value->tv_nsec -= 1000000000L;
  }
  choose_out *out = new choose_out();
  out->args[1] = value;
  out->len[1] = static_cast<int>(sizeof(*value));
  out->rval = 0;
  return out;
}

} // extern "C"
