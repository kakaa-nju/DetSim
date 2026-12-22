/* choose.cpp - outcome handlers for the filesystem choose regression.
 *
 * Choice 0 always keeps DetSim's default model (return nullptr).  Choice 1
 * replaces the whole syscall result: either an injected errno or a synthesized
 * output buffer at the syscall argument that carries the result struct.
 */
#include "net/emu.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

extern "C" {

static choose_out *make_errno(int error)
{
  choose_out *out = new choose_out();
  out->rval = -error;
  return out;
}

choose_out *choose_write(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(ENOSPC) : nullptr;
}

choose_out *choose_read(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EIO) : nullptr;
}

choose_out *choose_lseek(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  choose_out *out = new choose_out();
  out->rval = 4242;
  return out;
}

choose_out *choose_fstat(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  struct stat value;
  std::memset(&value, 0, sizeof(value));
  value.st_mode = S_IFREG | 0644;
  value.st_size = 777;
  choose_out *out = new choose_out();
  out->args[1] = std::malloc(sizeof(value));
  std::memcpy(out->args[1], &value, sizeof(value));
  out->len[1] = static_cast<int>(sizeof(value));
  out->rval = 0;
  return out;
}

choose_out *choose_newfstatat(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  if (choice != 1)
    return nullptr;
  struct stat value;
  std::memset(&value, 0, sizeof(value));
  value.st_mode = S_IFREG | 0640;
  value.st_size = 888;
  choose_out *out = new choose_out();
  out->args[2] = std::malloc(sizeof(value));
  std::memcpy(out->args[2], &value, sizeof(value));
  out->len[2] = static_cast<int>(sizeof(value));
  out->rval = 0;
  return out;
}

choose_out *choose_access(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EACCES) : nullptr;
}

choose_out *choose_close(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EIO) : nullptr;
}

choose_out *choose_unlink(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EBUSY) : nullptr;
}

choose_out *choose_unlinkat(int pid, int choice, const choose_in &in)
{
  (void)pid;
  (void)in;
  return choice == 1 ? make_errno(EBUSY) : nullptr;
}

} // extern "C"
