#include "emu.h"
#include "guest.h"
#include "monitor.h"
#include "state/state.h"
#include "user_plugin.h"
#include <cerrno>
#include <sys/syscall.h>
#include <time.h>

int choose_many[450] = {};
std::vector<std::string> choose_caller_names[450];
std::vector<std::pair<uintptr_t, uintptr_t>> choose_caller_ranges[450];
choose_func choose_syswhat[450] = {};

/* Syscalls whose outcome detsim can materialize today.
 *
 * Candidate-class recvfrom and the special gettimeofday path keep their own
 * handling. Value-class process syscalls are materialized inside their models,
 * read/write go through the I/O handlers (so pending-I/O semantics still
 * apply), and the filesystem calls let a ChooseFunc branch replace the whole
 * result after the default model would have run. */
bool emu_syscall_choice_supported(int nr)
{
  switch (nr)
  {
    /* candidate enumeration / special clock path */
    case SYS_gettimeofday:
    case SYS_recvfrom:
    /* value-class process information */
    case SYS_clock_gettime:
    case SYS_clock_getres:
    case SYS_time:
    case SYS_getrandom:
    case SYS_sysinfo:
    case SYS_sched_getaffinity:
    case SYS_uname:
    /* process, signal and resource-limit state */
    case SYS_rt_sigaction:
    case SYS_setitimer:
    case SYS_getitimer:
    case SYS_umask:
    case SYS_getrlimit:
    case SYS_prlimit64:
    case SYS_prctl:
    /* socket setup, sends and option queries */
    case SYS_sendto:
    case SYS_socket:
    case SYS_connect:
    case SYS_bind:
    case SYS_listen:
    case SYS_accept:
    case SYS_accept4:
    case SYS_setsockopt:
    case SYS_getsockopt:
    case SYS_getsockname:
    case SYS_getpeername:
    case SYS_shutdown:
    /* filesystem and descriptor calls */
    case SYS_read:
    case SYS_readv:
    case SYS_write:
    case SYS_writev:
    case SYS_pread64:
    case SYS_pwrite64:
    case SYS_pwritev:
    case SYS_open:
    case SYS_openat:
    case SYS_close:
    case SYS_lseek:
    case SYS_stat:
    case SYS_fstat:
    case SYS_lstat:
    case SYS_newfstatat:
    case SYS_statx:
    case SYS_chdir:
    case SYS_getcwd:
    case SYS_readlink:
    case SYS_readlinkat:
    case SYS_getdents64:
    case SYS_access:
    case SYS_faccessat:
    case SYS_faccessat2:
    case SYS_unlink:
    case SYS_unlinkat:
    case SYS_rename:
    case SYS_renameat:
    case SYS_renameat2:
    case SYS_mkdir:
    case SYS_mkdirat:
    case SYS_rmdir:
    case SYS_chmod:
    case SYS_fchmod:
    case SYS_fchmodat:
    case SYS_ftruncate:
    case SYS_fallocate:
    case SYS_fadvise64:
    case SYS_fsync:
    case SYS_fdatasync:
    case SYS_fcntl:
    case SYS_ioctl:
    case SYS_flock:
    case SYS_memfd_create:
    case SYS_pipe:
    case SYS_pipe2:
    case SYS_eventfd:
    case SYS_eventfd2:
      return true;
    default:
      return false;
  }
}

/* Every supported syscall except the two special cases requires a choose_
 * handler: recvfrom owns its candidate enumeration and gettimeofday has a
 * default time-stepping branch of its own. analyze_choose() uses this to
 * reject a configured choice point that has no way to branch. */
bool emu_syscall_uses_generic_choice(int nr)
{
  return emu_syscall_choice_supported(nr) &&
         nr != SYS_gettimeofday && nr != SYS_recvfrom;
}

static bool timeval_gt(const timeval &a, const timeval &b)
{
  return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_usec > b.tv_usec);
}

std::optional<long> emu_choose_result(pid_t pid, const syscall_info &info)
{
  if (ptmc_state.n_choose <= 0 || info.nr < 0 || info.nr >= 450)
    return std::nullopt;
  choose_func handler = choose_syswhat[info.nr];
  if (!handler)
    return std::nullopt;
  uint64_t args[6];
  for (int i = 0; i < 6; ++i)
    args[i] = static_cast<uint64_t>(info.args[i]);
  const int node = ptmc_state.cursor;
  choose_in in(info.nr, static_cast<int>(pid), node, args,
               ptmc_state.time[node]);
  choose_out *out = handler(static_cast<int>(pid), ptmc_state.choose, in);
  if (!out)
    return std::nullopt;
  const long result = emu_apply_choose_out(static_cast<int>(pid), info, *out);
  if (node >= 0 && node < NP)
  {
    if (info.nr == SYS_clock_gettime && result == 0 && out->args[1] &&
        out->len[1] >= static_cast<int>(sizeof(struct timespec)))
    {
      const int clk = static_cast<int>(info.args[0]);
      if (clk == CLOCK_REALTIME || clk == CLOCK_MONOTONIC ||
          clk == CLOCK_MONOTONIC_RAW || clk == CLOCK_MONOTONIC_COARSE ||
          clk == CLOCK_REALTIME_COARSE || clk == CLOCK_BOOTTIME)
      {
        const auto *ts = static_cast<const struct timespec *>(out->args[1]);
        if (ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000L)
        {
          const timeval chosen{ts->tv_sec, ts->tv_nsec / 1000};
          if (timeval_gt(chosen, ptmc_state.time[node]))
            ptmc_state.time[node] = chosen;
        }
      }
    }
    else if (info.nr == SYS_time && result > 0)
    {
      const timeval chosen{static_cast<time_t>(result), 0};
      if (timeval_gt(chosen, ptmc_state.time[node]))
        ptmc_state.time[node] = chosen;
    }
  }
  delete out;
  return result;
}

long emu_apply_choose_out(int pid, const syscall_info &info, const choose_out &out)
{
  for (int i = 0; i < 6; ++i)
  {
    if (!out.len[i])
      continue;
    if (!out.args[i])
      return -EFAULT;
    if (!guest_write_exact(pid, reinterpret_cast<void *>(info.args[i]),
                           out.args[i], static_cast<size_t>(out.len[i])))
      return -EFAULT;
  }
  return out.rval;
}

/* Default time advance per enumerated outcome when a ChoosePoint enables a
 * gettimeofday choice but no ChooseFunc plugin supplies values. */
static constexpr int64_t kDefaultTimeStepUs = 100;

/* Copy a candidate clock value to the guest; a rejected guest pointer must not
 * consume the virtual clock, and updates are strictly monotonic. */
static int emu_gettimeofday_write(int node, timeval result, struct timeval *tv,
                                  struct timezone *tz,
                                  bool allow_clock_update = true)
{
  if (tv && !guest_write_exact(ptmc_state.pids[node], tv, &result, sizeof(result)))
    return -EFAULT;
  const struct timezone zero{};
  if (tz && !guest_write_exact(ptmc_state.pids[node], tz, &zero, sizeof(zero)))
    return -EFAULT;
  if (allow_clock_update && timeval_gt(result, ptmc_state.time[node]))
    ptmc_state.time[node] = result;
  return 0;
}

/* Advance the virtual clock by `microseconds`. */
static timeval advance_clock(timeval current, int64_t microseconds)
{
  int64_t sec = current.tv_sec + microseconds / 1000000;
  int64_t usec = current.tv_usec + microseconds % 1000000;
  if (usec >= 1000000) { sec += 1; usec -= 1000000; }
  return {static_cast<time_t>(sec), static_cast<suseconds_t>(usec)};
}

int emu_gettimeofday(struct timeval *tv, struct timezone *tz)
{
  const int node = ptmc_state.cursor;
  const timeval current = ptmc_state.time[node];

  /* A configured ChooseFunc plugin owns the value of each enumerated outcome. */
  if (ptmc_state.n_choose != 0 && choose_syswhat[SYS_gettimeofday])
  {
    uint64_t args[6] = {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tv)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tz)), 0, 0, 0, 0};
    choose_in in(SYS_gettimeofday, ptmc_state.pids[node], node, args, current);
    choose_out *out = choose_syswhat[SYS_gettimeofday](ptmc_state.pids[node],
                                                       ptmc_state.choose, in);
    if (out)
    {
      timeval result = current;
      if (out->args[0] && out->len[0] >= static_cast<int>(sizeof(result)))
        result = *static_cast<const timeval *>(out->args[0]);
      else if (ptmc_state.choose > 0)
        result = advance_clock(current, kDefaultTimeStepUs * ptmc_state.choose);
      const int rval = out->rval;
      delete out;
      const int write_rc = emu_gettimeofday_write(node, result, tv, tz, rval == 0);
      return write_rc ? write_rc : rval;
    }
    /* A null outcome keeps the default branch below. */
  }

  /* No plugin: each enumerated outcome advances by one default step so the
   * branches observe different instants. */
  if (ptmc_state.n_choose != 0)
  {
    const int choice = ptmc_state.choose < 0 ? 0 : ptmc_state.choose;
    return emu_gettimeofday_write(node, advance_clock(current,
        kDefaultTimeStepUs * (choice + 1)), tv, tz);
  }

  return emu_gettimeofday_write(node, current, tv, tz);
}
