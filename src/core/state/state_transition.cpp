#include "state_transition.h"
#include "commands.h"
#include "config.h"
#include <algorithm>
#include "state_view.h"
#include "transition_profile.h"
#include "search/audit.h"
#include <array>
#include <cctype>
#include <string_view>
#include "user_plugin.h"
#include "search/compatibility.h"
#include "search/search_config.h"
#include "common.h"
#include "dwarf_info.h"
#include "runtime_profile.h"
#include "engine/thread_pool.h"
#include "engine/pending_syscall.h"
#include "pending_io.h"
#include <stdexcept>
#include <string>
#include <vector>
#include <algorithm>
#include "emu.h"
#include "fsstate.h"
#include "futexstate.h"
#include "guest.h"
#include "log_wrapper.h"
#include "ncurses_ui.h"
#include "proc_status.h"
#include "state_store.h"
#include "sysstate_store.h"
#include "utils.h"
#include "../engine/exec_engine.h"
#include "../engine/thread_manager.h"
#include "../engine/signal_handler.h"
#include "../syscall/dispatcher.h"
#include <fcntl.h>
#include <filesystem>
#include <limits.h>
#include <readline/readline.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/prctl.h>
#include <linux/prctl.h>
#include <sys/personality.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#include <monitor.h>

#define pids ptmc_state.pids

// Track VFS mmap operations between enter and exit
struct VfsMmapState
{
  bool active;
  int fd;
  off_t offset;
  size_t length;
};
static VfsMmapState g_vfs_mmap = {false, -1, 0, 0};

/* Upper bound on enumerated outcomes of a single syscall choice point. */
static constexpr int kMaxSyscallChoices = 1024;

/* Name a syscall in a configuration error without assuming a valid index. */
static const char *choice_syscall_name(int nr)
{
  return nr >= 0 && nr < 450 && syscalls[nr] ? syscalls[nr] : "unknown";
}

static pid_t current_actor_physical_tid()
{
  const int proc = ptmc_state.cursor;
  if (proc < 0 || proc >= NP)
    return -1;
  const auto &child = ptmc_state.running_state.child[proc];
  const int tidx = ptmc_state.current_thread_idx[proc];
  if (tidx >= 0 && tidx < static_cast<int>(child.threads.size()) &&
      child.threads[tidx].physical_tid > 0)
    return child.threads[tidx].physical_tid;
  return pids[proc];
}

int analyze_choose(struct syscall_info &info)
{
  const int nr = info.nr;
  if (nr < 0 || nr >= 450)
    return 0;

  if (!choose_caller_names[nr].empty())
  {
    const pid_t tid = current_actor_physical_tid();
    if (!dwarf_caller_matches(tid, choose_caller_ranges[nr]))
      return 0;
  }

  const auto &scfg = detsim::search::search_config();
  const bool budget_exhausted =
      scfg.fault_budget >= 0 &&
      ptmc_state.running_state.faults_used >=
          static_cast<uint32_t>(scfg.fault_budget);

  /* recvfrom owns its candidate enumeration: one branch per queued datagram
   * plus one timeout branch. A ChooseFunc cannot change this count. */
  if (nr == SYS_recvfrom)
  {
    const int choices = emu_recvfrom_get_choices(static_cast<int>(info.args[0]));
    if (choices > kMaxSyscallChoices)
      throw std::runtime_error("recvfrom choice count exceeds the supported limit");
    if (budget_exhausted && choices > 1)
      return choices - 1;
    return choices;
  }

  const int count = choose_many[nr];
  if (count <= 0)
    return 0;

  if (!emu_syscall_choice_supported(nr))
    throw std::runtime_error("Choice points are not supported for syscall " +
                             std::string(choice_syscall_name(nr)));
  if (emu_syscall_uses_generic_choice(nr) && !choose_syswhat[nr])
    throw std::runtime_error("Syscall " + std::string(choice_syscall_name(nr)) +
                             " requires a ChooseFunc choose_ handler");
  if (budget_exhausted && count > 1)
    return 1;
  return count;
}

extern "C" detsim::ui::NCursesUI *get_ncurses_ui();
void handle_user_choice()
{
  // Check if there's a preset choice from batch file
  if (ptmc_state.batch_choice_preset >= 0 &&
      ptmc_state.batch_choice_preset < ptmc_state.n_choose)
  {
    ptmc_state.choose = ptmc_state.batch_choice_preset;
    ptmc_state.batch_choice_preset = -1; // Clear preset after use
    UI_LOG_INFO("Using batch preset choice: %d", ptmc_state.choose);
    return;
  }

  detsim::ui::NCursesUI *ui = get_ncurses_ui();
  if (ui)
  {
    /* Use NCursesUI prompt */
    char prompt_buf[256];
    snprintf(prompt_buf, sizeof(prompt_buf), "Choose from %d options",
             ptmc_state.n_choose);
    ptmc_state.choose =
        ui->prompt_int(prompt_buf, 0, 0, ptmc_state.n_choose - 1);
  }
  else
  {
    /* In batch mode (-b) or when stdin is a background TTY (e.g. under `timeout`),
     * never invoke readline() (which triggers SIGTTIN/SIGTTOU stop). */
    if (is_batch_mode() || stdin_is_background_tty())
    {
      UI_LOG_INFO("Batch/non-interactive choice fallback: selecting 0 of %d", ptmc_state.n_choose);
      ptmc_state.choose = 0;
      return;
    }
    /* Fallback to readline */
    static char *line_read;
    UI_LOG_INFO("Here comes with %d choices.", ptmc_state.n_choose);
    line_read = readline("You choose? [0, N): ");
    if (!line_read)
    {
      /* End of input (batch script or pipe): take the first outcome. */
      ptmc_state.choose = 0;
      return;
    }
    while (sscanf(line_read, "%d", &ptmc_state.choose) != 1 ||
           ptmc_state.choose < 0 ||
           ptmc_state.choose >= ptmc_state.n_choose)
    {
      free(line_read);
      line_read = readline("Please make legal choice: ");
      if (!line_read)
      {
        ptmc_state.choose = 0;
        return;
      }
    }
    free(line_read);
  }
}

void handle_auto_choice()
{
  if (ptmc_state.n_choose == 0)
    return;

  switch (ptmc_state.mode)
  {
    case PTMC_STATE::MODE_RAND:
      ptmc_state.choose = rand() % ptmc_state.n_choose;
      break;
    case PTMC_STATE::MODE_DFS:
      if (ptmc_state.choose < 0)
      {
        ptmc_state.choose = rand() % ptmc_state.n_choose;
      }
      break;
    default:
      break;
  }
}

int exec_once(const sys_state &s, syscall_info &info, bool *out_all_local = nullptr)
{
  if (out_all_local) *out_all_local = false;
  ExecutionEngine* engine = exec::get_engine();
  if (!engine) {
    LOG_ERROR("ExecutionEngine not initialized");
    return CKPT_STOP;
  }

  ExecResult result = engine->execute_step(s, info);
  if (out_all_local) *out_all_local = result.all_local;

  switch (result.status) {
    case ExecStatus::EXIT:
      LOG_INFO("Tracee %d exited", ptmc_state.cursor);
      break;
    case ExecStatus::CRASH:
      LOG_INFO("Tracee %d crashed", ptmc_state.cursor);
      break;
    case ExecStatus::DISCARD:
      LOG_DEBUG("Tracee %d execution discarded", ptmc_state.cursor);
      break;
    default:
      break;
  }

  return result.checkpoint_decision;
}

/* Returns one line per violated property, without the state identity: the
 * caller prints them once the state has been committed. The hash a diagnostic
 * names has to be the hash the state is stored under, and that identity only
 * exists after the post-check UserState capture has been folded in. */
/* Node whose state an assertion observes: an explicit traceeN(...) or traceeN:
 * prefix, otherwise the transition's actor. Returns -1 when the text does not
 * name a node of this fixed-NP build, leaving the evaluator to report it. */
static int assertion_node(std::string_view text, unsigned actor)
{
  size_t i = 0;
  while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
  static constexpr std::string_view prefix = "tracee";
  if (text.compare(i, prefix.size(), prefix) != 0) return static_cast<int>(actor);
  i += prefix.size();
  const size_t digits = i;
  int node = 0;
  while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
    node = node * 10 + (text[i] - '0');
    if (node >= NP) return -1;
    ++i;
  }
  if (i == digits || i >= text.size()) return -1;
  if (text[i] != '(' && text[i] != ':') return -1;
  return node;
}

static std::vector<std::string> check_assertions(const sys_state& state, unsigned actor)
{
  /* Both property surfaces are optional, and either may be configured alone:
   * the config's "Assertions" list and the "UserCheck" plugin.  Skipping the
   * whole function when no assertion string is configured used to silently
   * disable a loaded UserCheck plugin, which is exactly the shape this agent
   * produces (a check.c and no hand-written assertion strings).  So bail out
   * only when neither surface exists. */
  std::vector<std::string> failures;
  for (int node = 0; node < NP; ++node) {
    if (DISHUNG(state.status[node])) {
      failures.push_back("Guest spin/infinite loop detected on node " +
                         std::to_string(node));
    }
  }
  if (!failures.empty()) return failures;
  if (ptmc_state.assertions.empty() && !detsim::user_plugin::has_check_inline())
    return failures;

  if (!ptmc_state.assertions.empty())
  {
    const detsim::StateView view(state);
    for (const auto& assertion : ptmc_state.assertions) {
      /* A terminated process no longer owns the objects it ran with: its image
       * holds whatever the exit path left behind, so an address it published
       * (a pointer to its own stack, say) no longer names that object. Its own
       * properties are therefore not evaluated; the other nodes keep theirs. */
      const int node = assertion_node(assertion, actor);
      if (node >= 0 && DISDEAD(state.status[node])) continue;
      if (!view.evaluate(actor, assertion))
        failures.push_back("Assertion \"" + assertion + "\" fail");
    }
  }
  /* A failing assertion already decides the state and the plugin is not
   * consulted then, exactly as before. */
  if (!failures.empty()) return failures;
  /* The plugin receives the whole state and walks the nodes it cares about, so
   * it can only be skipped once no process is left to describe. */
  bool any_alive = false;
  for (int node = 0; node < NP; ++node)
    if (DISALIVE(state.status[node])) { any_alive = true; break; }
  if (any_alive)
  {
    /* Timed only in a PROFILER=1 build; otherwise the scope is empty. */
    const detsim::profile::Scope check_scope(detsim::profile::kCheck);
    if (detsim::user_plugin::check_state(state, actor))
      failures.emplace_back("User check failed");
  }
  return failures;
}

/* Name the committed state in the property diagnostics. */
static void report_property_failures(const sys_state& state,
                                     const std::vector<std::string>& failures)
{
  for (const auto& failure : failures)
    detsim::ui::ui_printf("%s at sys_state " HASH_FORMAT "!\n",
                          failure.c_str(), state.ss_hash);
}

timeval timeout_action_clock(const sys_state& source,int process,int thread) {
  if (process<0 || process>=NP) throw std::runtime_error("Timeout process index out of range");
  if (DISDEAD(source.status[process]) || source.property_failed)
    throw ActionRejected("actor belongs to a terminal state");
  const auto& child=source.child[process];
  validate_pending_syscalls(child);
  if (thread<0 || thread>=static_cast<int>(child.threads.size()))
    throw ActionRejected("thread index out of range");
  const auto& actor=child.threads[thread];
  if (!actor.alive || !actor.pending_syscall || actor.pending_syscall->phase!=PendingPhase::Waiting || !actor.pending_syscall->deadline)
    throw ActionRejected("actor requires a waiting syscall with a finite deadline");
  const auto& pending=*actor.pending_syscall;
  syscall_info call{};call.nr=pending.nr;
  std::copy(std::begin(pending.args),std::end(pending.args),call.args);
  if (pending.reason==PendingReason::Io && io_retry_ready(child,call))
    throw ActionRejected("I/O is already ready");
  return pending_timeout_clock(child.tv,*pending.deadline);
}

static bool is_idle_poll_timeout(const tracee_state& child,
                                 const PendingSyscall& pending,
                                 int64_t threshold_ms)
{
  if (!pending.deadline.has_value())
    return false;
  switch (pending.nr) {
    case SYS_epoll_wait:
    case SYS_epoll_pwait:
    case SYS_epoll_pwait2:
    case SYS_poll:
    case SYS_pselect6:
    case SYS_nanosleep:
    case SYS_clock_nanosleep:
      break;
    default:
      return false;
  }
  const timeval target = pending_timeout_clock(child.tv, *pending.deadline);
  const int64_t delta_us =
      (static_cast<int64_t>(target.tv_sec) - static_cast<int64_t>(child.tv.tv_sec)) * 1000000LL +
      (static_cast<int64_t>(target.tv_usec) - static_cast<int64_t>(child.tv.tv_usec));
  return delta_us <= threshold_ms * 1000LL;
}

std::vector<ActorAction> enabled_actor_actions(const sys_state& source) {
  const detsim::profile::DetailScope enable_scope(detsim::profile::kEnableActions);
  const auto& scfg = detsim::search::search_config();
  std::vector<ActorAction> normal_actions;
  struct TimeoutCandidate {
    ActorAction action;
    timeval target;
    bool is_idle;
  };
  std::vector<TimeoutCandidate> timeout_actions;
  if (source.property_failed) return normal_actions;

  for (int process=0;process<NP;++process) {
    if (DISDEAD(source.status[process])) continue;
    const auto& child=source.child[process];
    child.validate_io_state();
    int canonical_ready_slot = -1;
    int canonical_fallback_slot = -1;
    for (size_t thread=0;thread<child.threads.size();++thread) {
      const auto& actor=child.threads[thread];
      if (!actor.alive) continue;
      if (!actor.pending_syscall || actor.pending_syscall->phase!=PendingPhase::Waiting) {
        const int slot = static_cast<int>(thread);
        if (!scfg.mt_canonical) {
          normal_actions.push_back({process, slot, TransitionAction::Normal});
        } else if (scfg.mt_expose_threads.count(slot)) {
          normal_actions.push_back({process, slot, TransitionAction::Normal});
        } else {
          if (actor.pending_syscall &&
              (actor.pending_syscall->phase == PendingPhase::Ready ||
               actor.pending_syscall->phase == PendingPhase::Retry)) {
            if (canonical_ready_slot < 0)
              canonical_ready_slot = slot;
          } else if (canonical_fallback_slot < 0) {
            canonical_fallback_slot = slot;
          }
        }
      } else if (actor.pending_syscall->deadline) {
        timeval target{};
        try { target = timeout_action_clock(source,process,thread); }
        catch (const ActionRejected&) { continue; }
        const bool is_idle = scfg.idle_suppress &&
            is_idle_poll_timeout(child, *actor.pending_syscall, scfg.idle_poll_threshold_ms);
        timeout_actions.push_back({{process,static_cast<int>(thread),TransitionAction::Timeout}, target, is_idle});
      }
    }
    if (scfg.mt_canonical) {
      const int chosen = canonical_ready_slot >= 0 ? canonical_ready_slot : canonical_fallback_slot;
      if (chosen >= 0)
        normal_actions.push_back({process, chosen, TransitionAction::Normal});
    }
  }

  std::vector<ActorAction> result;
  result.reserve(normal_actions.size() + timeout_actions.size());
  if (scfg.idle_suppress) {
    if (!normal_actions.empty()) {
      result = std::move(normal_actions);
      for (const auto& tc : timeout_actions) {
        if (!tc.is_idle)
          result.push_back(tc.action);
      }
    } else if (!timeout_actions.empty()) {
      timeval earliest = timeout_actions[0].target;
      for (size_t i = 1; i < timeout_actions.size(); ++i) {
        const auto& t = timeout_actions[i].target;
        if (t.tv_sec < earliest.tv_sec ||
            (t.tv_sec == earliest.tv_sec && t.tv_usec < earliest.tv_usec)) {
          earliest = t;
        }
      }
      for (const auto& tc : timeout_actions) {
        if (tc.target.tv_sec == earliest.tv_sec && tc.target.tv_usec == earliest.tv_usec)
          result.push_back(tc.action);
      }
    }
  } else {
    result = std::move(normal_actions);
    for (const auto& tc : timeout_actions)
      result.push_back(tc.action);
  }

  // Append crash-and-restart actions when enabled and within crash/fault budgets.
  if (scfg.crash.enabled &&
      source.crashes_used < scfg.crash.max_crashes &&
      (scfg.fault_budget < 0 ||
       source.faults_used < static_cast<uint32_t>(scfg.fault_budget))) {
    auto emit_for_node = [&](int p) {
      if (p < 0 || p >= NP || DISDEAD(source.status[p]))
        return;
      if (scfg.crash.clean)
        result.push_back({p, 0, TransitionAction::CrashClean});
      if (scfg.crash.power_loss)
        result.push_back({p, 0, TransitionAction::CrashPowerLoss});
    };
    if (scfg.crash.nodes.empty()) {
      for (int p = 0; p < NP; ++p)
        emit_for_node(p);
    } else {
      for (int p : scfg.crash.nodes)
        emit_for_node(p);
    }
  }

  // Append network partition (isolate/heal) actions when enabled.
  if (scfg.net_fault.enabled) {
    auto emit_net_for_node = [&](int p) {
      if (p < 0 || p >= NP || p >= 64 || DISDEAD(source.status[p]))
        return;
      const bool isolated = source.net_drop_mask[p] != 0;
      if (!isolated &&
          source.partitions_used < scfg.net_fault.max_partitions &&
          (scfg.fault_budget < 0 ||
           source.faults_used < static_cast<uint32_t>(scfg.fault_budget))) {
        result.push_back({p, 0, TransitionAction::NetIsolate});
      }
      if (isolated && scfg.net_fault.allow_heal) {
        result.push_back({p, 0, TransitionAction::NetHeal});
      }
    };
    if (scfg.net_fault.nodes.empty()) {
      for (int p = 0; p < NP; ++p)
        emit_net_for_node(p);
    } else {
      for (int p : scfg.net_fault.nodes)
        emit_net_for_node(p);
    }
  }
  return result;
}

std::vector<ActorAction> enumerated_actor_actions(const sys_state& source) {
  auto actions = enabled_actor_actions(source);
  if (!detsim::search::search_config().symmetry || actions.size() <= 1)
    return actions;
  std::vector<int> rep(NP, -1);
  for (int p = 0; p < NP; ++p) {
    for (int q = 0; q < p; ++q) {
      if (source.status[p] == source.status[q] &&
          source.ts_hash[p] == source.ts_hash[q] &&
          source.user_state[p] == source.user_state[q]) {
        rep[p] = q;
        break;
      }
    }
  }
  std::vector<ActorAction> filtered;
  filtered.reserve(actions.size());
  for (const auto& action : actions) {
    if (action.process >= 0 && action.process < NP && rep[action.process] >= 0)
      continue;
    filtered.push_back(action);
  }
  return filtered;
}

static TransitionResult execute_crash_restart(const sys_state &source_state,
                                              int node, bool power_loss)
{
  if (node < 0 || node >= NP)
    throw std::runtime_error("Crash restart node index out of range");
  if (source_state.property_failed)
    throw std::runtime_error("Cannot crash-restart a terminal property violation");
  if (ptmc_state.initial_ts_hash[node] == 0)
    throw std::runtime_error("Missing initial boot snapshot for crash restart");

  TransitionResult result;
  ptmc_state.cursor = node;
  ptmc_state.n_choose = 0;

  auto t1 = std::chrono::high_resolution_clock::now();
  source_state.recover_running_state();
  auto t2 = std::chrono::high_resolution_clock::now();
  result.restore_time =
      std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1);

  // Close every open socket on `node` so connected peers observe TCP EOF.
  std::vector<int> sock_fds;
  for (const auto &[fd, sock] : ptmc_state.sock_states[node].sockets()) {
    (void)sock;
    sock_fds.push_back(fd);
  }
  for (int fd : sock_fds)
    ptmc_state.sock_states[node].do_close(fd);

  // Compute surviving VFS (durable snapshot on power loss, full VFS on clean crash).
  FileSystemState surviving_fs = source_state.child[node].fs_state;
  surviving_fs.apply_crash(power_loss, ptmc_state.initial_cwd[node]);
  // Re-attach boot-time open descriptors (e.g. stdio fds 0/1/2) matching fresh_fd_mgr.
  surviving_fs.open_files = ptmc_state.initial_boot_child[node].fs_state.open_files;

  // Restore ONLY `node`'s process image to its boot snapshot.
  ptmc_state.initial_boot_child[node].recover_single_node(
      node, ptmc_state.initial_ts_hash[node]);

  // Reinstall fresh FdManager, surviving VFS, clean SockState, and boot metadata.
  auto fresh_fd_mgr =
      std::make_shared<FdManager>(ptmc_state.initial_boot_child[node].fd_manager_state);
  ptmc_state.fd_managers[node] = fresh_fd_mgr;
  surviving_fs.set_fd_manager(fresh_fd_mgr);

  SockState fresh_sock = ptmc_state.initial_boot_child[node].sock_state;
  fresh_sock.set_fd_manager(fresh_fd_mgr);

  ptmc_state.fs_states[node] = std::move(surviving_fs);
  ptmc_state.sock_states[node] = std::move(fresh_sock);
  ptmc_state.process_states[node] = ptmc_state.initial_boot_child[node].process_state;
  ptmc_state.current_thread_idx[node] = 0;
  ptmc_state.status[node] = 0;
  memset(ptmc_state.thread_blocked[node], 0, sizeof(ptmc_state.thread_blocked[node]));
  memset(ptmc_state.thread_exited[node], 0, sizeof(ptmc_state.thread_exited[node]));

  tracee_state boot_child = ptmc_state.initial_boot_child[node];
  boot_child.fs_state = ptmc_state.fs_states[node];
  boot_child.sock_state = ptmc_state.sock_states[node];
  boot_child.fd_manager_state = *fresh_fd_mgr;
  boot_child.current_thread_idx = 0;
  ptmc_state.running_state.child[node] = boot_child;
  if (ThreadManager *tm = thread::get_manager(node))
    tm->sync_from_tracee_state(ptmc_state.running_state.child[node]);

  // Advance virtual clock monotonically by restart_delay_ms.
  const int64_t delay_ms = detsim::search::search_config().crash.restart_delay_ms;
  timeval next_tv = source_state.child[node].tv;
  if (delay_ms > 0) {
    int64_t total_us = static_cast<int64_t>(next_tv.tv_usec) + delay_ms * 1000LL;
    next_tv.tv_sec += total_us / 1000000LL;
    next_tv.tv_usec = static_cast<suseconds_t>(total_us % 1000000LL);
  }
  ptmc_state.time[node] = next_tv;
  ptmc_state.tracee_image_dirty[node] = true;

  // Prepare syscall_info table: peers keep theirs, restarted node resets to boot.
  syscall_info new_syscalls[NP][MAX_THREADS_PER_PROCESS];
  for (int i = 0; i < NP; ++i)
    memcpy(new_syscalls[i], source_state.child[i].si,
           sizeof(syscall_info) * MAX_THREADS_PER_PROCESS);
  memcpy(new_syscalls[node], ptmc_state.initial_boot_child[node].si,
         sizeof(syscall_info) * MAX_THREADS_PER_PROCESS);

  // Propagate EOF readiness to peer nodes waiting on sockets to `node`.
  refresh_pending_syscalls();

  const int transition_choice =
      power_loss ? DETSIM_CHOICE_CRASH_POWERLOSS : DETSIM_CHOICE_CRASH_CLEAN;
  detsim::search::audit::syscall(transition_choice);

  auto t3 = std::chrono::high_resolution_clock::now();
  {
    const detsim::profile::DetailScope capture_scope(detsim::profile::kCaptureTotal);
    result.new_state = sys_state(new_syscalls, &source_state, false);
  }
  result.new_state.faults_used = source_state.faults_used + 1;
  result.new_state.crashes_used = source_state.crashes_used + 1;

  std::vector<std::string> failures;
  {
    const detsim::profile::DetailScope assertions_scope(detsim::profile::kCheckAssertions);
    failures = check_assertions(result.new_state, node);
  }
  result.property_violation = !failures.empty();
  {
    const detsim::profile::DetailScope user_state_scope(detsim::profile::kUserStateCapture);
    result.new_state.capture_user_state();
  }
  result.new_state.abstract_hash =
      detsim::user_plugin::compute_abstract_state(result.new_state);
  result.new_state.has_abstract_hash = true;
  result.new_state.property_failed = result.property_violation;
  {
    detsim::profile::Scope commit_scope(detsim::profile::kCheckpoint);
    const detsim::profile::DetailScope commit_detail(detsim::profile::kCommitMetadata);
    result.new_state.commit_metadata();
  }
  report_property_failures(result.new_state, failures);
  auto t4 = std::chrono::high_resolution_clock::now();
  result.save_time =
      std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3);
  result.code = CKPT_YES;
  result.last_step_was_local = false;

  {
    const detsim::profile::DetailScope tree_scope(detsim::profile::kTreeAdd);
    state_tree_add(source_state, result.new_state, node, transition_choice);
  }
  detsim::search::audit::edge(source_state.ss_hash, result.new_state.ss_hash,
                              node, 0, transition_choice, 0,
                              static_cast<int>(CKPT_YES),
                              result.property_violation);
  ptmc_state.running_state = result.new_state;
  for (int i = 0; i < NP; ++i)
    ptmc_state.tracee_image_dirty[i] = false;
  return result;
}

static TransitionResult execute_net_partition(const sys_state &source_state,
                                              int node, bool isolate)
{
  TransitionResult result;
  if (node < 0 || node >= NP || node >= 64)
    throw std::runtime_error("Network partition node index out of range");
  if (source_state.property_failed)
    throw std::runtime_error("Cannot execute a terminal property violation; load a predecessor state first");

  auto t1 = std::chrono::high_resolution_clock::now();
  source_state.recover_running_state();
  auto t2 = std::chrono::high_resolution_clock::now();
  result.restore_time = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1);

  struct syscall_info new_syscalls[NP][MAX_THREADS_PER_PROCESS]{};
  for (int i = 0; i < NP; ++i)
    for (int t = 0; t < MAX_THREADS_PER_PROCESS; ++t)
      new_syscalls[i][t] = source_state.child[i].si[t];

  std::array<uint64_t, NP> next_mask = source_state.net_drop_mask;
  if (isolate) {
    uint64_t all_others = 0;
    for (int other = 0; other < NP && other < 64; ++other) {
      if (other == node) continue;
      all_others |= (1ULL << other);
      if (detsim::search::search_config().net_fault.symmetric)
        next_mask[other] |= (1ULL << node);
    }
    next_mask[node] |= all_others;
  } else {
    next_mask[node] = 0;
    for (int other = 0; other < NP && other < 64; ++other) {
      next_mask[other] &= ~(1ULL << node);
    }
  }
  ptmc_state.running_state.net_drop_mask = next_mask;

  const int transition_choice =
      isolate ? DETSIM_CHOICE_NET_ISOLATE : DETSIM_CHOICE_NET_HEAL;
  detsim::search::audit::syscall(transition_choice);

  auto t3 = std::chrono::high_resolution_clock::now();
  {
    const detsim::profile::DetailScope capture_scope(detsim::profile::kCaptureTotal);
    result.new_state = sys_state(new_syscalls, &source_state, false);
  }
  result.new_state.net_drop_mask = next_mask;
  result.new_state.faults_used = source_state.faults_used + (isolate ? 1u : 0u);
  result.new_state.partitions_used = source_state.partitions_used + (isolate ? 1u : 0u);

  std::vector<std::string> failures;
  {
    const detsim::profile::DetailScope assertions_scope(detsim::profile::kCheckAssertions);
    failures = check_assertions(result.new_state, node);
  }
  result.property_violation = !failures.empty();
  {
    const detsim::profile::DetailScope user_state_scope(detsim::profile::kUserStateCapture);
    result.new_state.capture_user_state();
  }
  result.new_state.abstract_hash =
      detsim::user_plugin::compute_abstract_state(result.new_state);
  result.new_state.has_abstract_hash = true;
  result.new_state.property_failed = result.property_violation;
  {
    detsim::profile::Scope commit_scope(detsim::profile::kCheckpoint);
    const detsim::profile::DetailScope commit_detail(detsim::profile::kCommitMetadata);
    result.new_state.commit_metadata();
  }
  report_property_failures(result.new_state, failures);
  auto t4 = std::chrono::high_resolution_clock::now();
  result.save_time =
      std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3);
  result.code = CKPT_YES;
  result.last_step_was_local = false;

  {
    const detsim::profile::DetailScope tree_scope(detsim::profile::kTreeAdd);
    state_tree_add(source_state, result.new_state, node, transition_choice);
  }
  detsim::search::audit::edge(source_state.ss_hash, result.new_state.ss_hash,
                              node, 0, transition_choice, 0,
                              static_cast<int>(CKPT_YES),
                              result.property_violation);
  ptmc_state.running_state = result.new_state;
  return result;
}

TransitionResult state_transition(const sys_state &source_state,
                                  int process_index, int requested_thread, TransitionAction action)
{
  if (&source_state == &ptmc_state.running_state) {
    const sys_state detached_source=source_state;
    return state_transition(detached_source,process_index,requested_thread,action);
  }
  if (process_index < 0 || process_index >= NP)
    throw std::runtime_error("Transition process index out of range");
  if (action == TransitionAction::CrashClean ||
      action == TransitionAction::CrashPowerLoss) {
    return execute_crash_restart(source_state, process_index,
                                 action == TransitionAction::CrashPowerLoss);
  }
  if (action == TransitionAction::NetIsolate ||
      action == TransitionAction::NetHeal) {
    return execute_net_partition(source_state, process_index,
                                 action == TransitionAction::NetIsolate);
  }
  if (action != TransitionAction::Normal && action != TransitionAction::Timeout)
    throw std::runtime_error("Invalid transition action");
  if (action == TransitionAction::Timeout) {
    if (requested_thread == -1) requested_thread = source_state.child[process_index].current_thread_idx;
    (void)timeout_action_clock(source_state,process_index,requested_thread);
  }
  if (DISDEAD(source_state.status[process_index]))
    throw std::runtime_error("Cannot execute a terminated process; load a predecessor state first");
  if (source_state.property_failed)
    throw std::runtime_error("Cannot execute a terminal property violation; load a predecessor state first");
  if (requested_thread < -1 || requested_thread >= static_cast<int>(source_state.child[process_index].threads.size()))
    throw std::runtime_error("Transition thread index out of range");
  if (action == TransitionAction::Normal && requested_thread >= 0) {
    const auto& actor=source_state.child[process_index].threads[requested_thread];
    if (!actor.alive || (actor.pending_syscall && actor.pending_syscall->phase == PendingPhase::Waiting))
      throw std::runtime_error("Transition thread is not runnable");
  }
  TransitionResult result;
  ptmc_state.cursor = process_index;
#if DETSIM_ENABLE_TRANSITION_PROFILE
  if (detsim::profile::enabled())
    ++detsim::profile::totals().transitions;
#endif

  // restore state to tracees with timing
  auto t1 = std::chrono::high_resolution_clock::now();
  {
    detsim::profile::Scope restore_scope(detsim::profile::kRestore);
    source_state.recover_running_state();
  }
  auto t2 = std::chrono::high_resolution_clock::now();
  result.restore_time =
      std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1);

  if (requested_thread >= 0) {
    ptmc_state.current_thread_idx[process_index]=requested_thread;
    ptmc_state.running_state.child[process_index].current_thread_idx=requested_thread;
  }

  // do syscalls - copy per-thread syscall info for each process
  syscall_info new_syscalls[NP][MAX_THREADS_PER_PROCESS];
  for (int i = 0; i < NP; i++)
    memcpy(new_syscalls[i], source_state.child[i].si, sizeof(syscall_info) * MAX_THREADS_PER_PROCESS);

  // Get current thread index for the active process
  int thread_idx = ptmc_state.current_thread_idx[process_index];
  syscall_info executed = new_syscalls[process_index][thread_idx];
  int ckpt;
  bool step_all_local = false;
  // A pending completion/timeout does not pass through syscall choice discovery.
  // Every action starts without the previous actor's cardinality, while an
  // explicit preset remains available to this action's actual syscall handler.
  ptmc_state.n_choose=0;
  if (action == TransitionAction::Timeout) {
    timeval target;
    try { target=timeout_action_clock(ptmc_state.running_state,process_index,thread_idx); }
    catch (const ActionRejected& error) {
      throw std::runtime_error(std::string("Admitted timeout became ineligible after restore: ")+error.what());
    }
    const auto& actor = ptmc_state.running_state.child[process_index].threads.at(thread_idx);
    const auto logical_tid = actor.tid;
    const auto physical_tid = actor.physical_tid;
    ptmc_state.time[process_index] = target;
    ptmc_state.tracee_image_dirty[process_index] = true;
    if (!expire_pending_syscall(process_index, logical_tid) ||
        !complete_pending_syscall(process_index, physical_tid, executed))
      throw std::runtime_error("Admitted timeout failed to complete");
    ckpt = CKPT_YES;
  } else {
    detsim::profile::Scope syscall_scope(detsim::profile::kSyscall);
    ckpt = exec_once(source_state, executed, &step_all_local);
  }
  if (ckpt == CKPT_DISCARD) {
    // Discard means no guest step ran and tracee images remain identical to
    // source_state; skip snapshot capture, assertions, commit, and tree add.
    ptmc_state.running_state = source_state;
    result.new_state = source_state;
    result.code = CKPT_DISCARD;
    result.property_violation = source_state.property_failed;
    result.save_time = std::chrono::microseconds(0);
    return result;
  }
  detsim::search::audit::syscall(action == TransitionAction::Timeout ? DETSIM_CHOICE_TIMEOUT : executed.nr);
  const int transition_choice = action == TransitionAction::Timeout ? DETSIM_CHOICE_TIMEOUT :
      (ptmc_state.n_choose ? ptmc_state.choose : -1);
  // Automatic execution may skip a blocked/exited thread. Attribute the
  // completed syscall to the actor that actually ran, preserving other slots.
  const bool mt_canon = detsim::search::search_config().mt_canonical;
  thread_idx = ptmc_state.current_thread_idx[process_index];
  if (!mt_canon && requested_thread>=0 && thread_idx!=requested_thread)
    throw std::runtime_error("Explicit transition actor changed during execution");
  const auto& runtime_child=ptmc_state.running_state.child[process_index];
  if (thread_idx >= 0 && thread_idx < MAX_THREADS_PER_PROCESS)
    new_syscalls[process_index][thread_idx] = executed;
  if (mt_canon) {
    const size_t limit = std::min(runtime_child.threads.size(), size_t(MAX_THREADS_PER_PROCESS));
    for (size_t slot = 0; slot < limit; ++slot)
      new_syscalls[process_index][slot] = runtime_child.si[slot];
  } else {
    // A modeled clone publishes a stopped logical child during this transition.
    // Carry its initial child-side syscall result into the candidate snapshot.
    for (size_t slot=source_state.child[process_index].threads.size(); slot<runtime_child.threads.size(); ++slot)
      new_syscalls[process_index][slot]=runtime_child.si[slot];
  }

  // Grant readiness without consuming a peer's data or publishing its return.
  {
    const detsim::profile::DetailScope refresh_scope(detsim::profile::kRefreshPending);
    refresh_pending_syscalls();
  }

  // save state with timing
  auto t3 = std::chrono::high_resolution_clock::now();
  {
    const detsim::profile::DetailScope capture_scope(detsim::profile::kCaptureTotal);
    result.new_state = sys_state(new_syscalls, &source_state, false);
  }
  /* User-visible property surface: the state assertions and the UserCheck
   * hook observe every newly captured state (including discarded steps, as
   * the historical tracer did) without changing branch ownership. */
  std::vector<std::string> failures;
  {
    const detsim::profile::DetailScope assertions_scope(detsim::profile::kCheckAssertions);
    failures = check_assertions(result.new_state, process_index);
  }
  result.property_violation = !failures.empty();
  /* The check may record observations in its shadow (for example the leader of
   * each term). Re-read it so those observations belong to this state and are
   * restored with it, then let them enter the identity. This is the only
   * capture point for a transition: the constructor deliberately inherits the
   * predecessor's blob, because a shadow read before the check has run could
   * only repeat what the predecessor already said. */
  {
    const detsim::profile::DetailScope user_state_scope(detsim::profile::kUserStateCapture);
    result.new_state.capture_user_state();
  }
  result.new_state.abstract_hash =
      detsim::user_plugin::compute_abstract_state(result.new_state);
  result.new_state.has_abstract_hash = true;
  // Property result, fault accounting, and user state are committed with the
  // product-state identity.
  result.new_state.property_failed = result.property_violation;
  const auto &scfg = detsim::search::search_config();
  if (scfg.fault_budget >= 0 && action != TransitionAction::Timeout &&
      ptmc_state.n_choose > 0 && transition_choice >= 0)
  {
    const bool budget_exhausted =
        source_state.faults_used >= static_cast<uint32_t>(scfg.fault_budget);
    bool fault_taken = false;
    if (!budget_exhausted)
    {
      if (executed.nr == SYS_recvfrom)
        fault_taken = (ptmc_state.n_choose > 1 &&
                       transition_choice == ptmc_state.n_choose - 1);
      else if (scfg.net_fault.tcp_write_eagain &&
               (executed.nr == SYS_write || executed.nr == SYS_sendto))
        fault_taken = (transition_choice > 0);
      else if (executed.nr >= 0 && executed.nr < 450 &&
               choose_many[executed.nr] > 0)
        fault_taken = (transition_choice > 0);
    }
    if (fault_taken)
      result.new_state.faults_used = source_state.faults_used + 1;
  }
  {
    detsim::profile::Scope commit_scope(detsim::profile::kCheckpoint);
    const detsim::profile::DetailScope commit_detail(detsim::profile::kCommitMetadata);
    result.new_state.commit_metadata();
  }
  /* The identity is final now, so the diagnostics can name the stored state. */
  report_property_failures(result.new_state, failures);
  auto t4 = std::chrono::high_resolution_clock::now();
  result.save_time =
      std::chrono::duration_cast<std::chrono::microseconds>(t4 - t3);
  result.code = static_cast<TransitionResultCode>(ckpt);
  result.last_step_was_local =
      (action == TransitionAction::Normal) &&
      step_all_local &&
      (ptmc_state.n_choose <= 1) &&
      (ckpt == CKPT_YES);

  // add to state tree for future exploration
  {
    const detsim::profile::DetailScope tree_scope(detsim::profile::kTreeAdd);
    state_tree_add(source_state, result.new_state, process_index,
                   transition_choice);
  }
  detsim::search::audit::edge(source_state.ss_hash, result.new_state.ss_hash,
                             process_index, thread_idx, transition_choice,
                             ptmc_state.n_choose, static_cast<int>(ckpt),
                             result.property_violation);
  {
    const detsim::profile::DetailScope running_scope(detsim::profile::kRunningCopy);
    ptmc_state.running_state = result.new_state;
  }
  for (int node=0; node<NP; ++node) ptmc_state.tracee_image_dirty[node]=false;
  return result;
}

static pid_t tracer_owner = 0;
static SysStateStore *metadata_store = nullptr;
static StateStore *snapshot_store = nullptr;

// Only the tracer owns these children. Never signal its whole process group:
// that group may also contain a shell, test driver, or unrelated workload.
static void terminate_tracees()
{
  if (getpid() != tracer_owner)
    return;
  for (int i = 0; i < NP; ++i)
  {
    pid_t child = pids[i];
    if (child <= 0)
      continue;
    int status = 0;
    pid_t result;
    do {
      result = waitpid(child, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    // An exited/reaped tracee PID may have been reused: only kill an owned child.
    if (result >= 0 && !(result == child && (WIFEXITED(status) || WIFSIGNALED(status))))
    {
      const bool isolated = getpgid(child) == child;
      kill(child, SIGKILL);
      // A ptraced group leader cannot be reaped before its worker tasks.
      // Wait only for this tracee's dedicated group, never unrelated children.
      if (isolated) {
        for (;;) {
          const auto reaped = waitpid(-child, nullptr, __WALL);
          if (reaped > 0 || (reaped < 0 && errno == EINTR)) continue;
          break;
        }
      } else {
        // Startup failed before group isolation; no guest threads could start.
        while (waitpid(child, nullptr, __WALL) < 0 && errno == EINTR) {}
      }
    }
    pids[i] = 0;
  }
}

static void exit_all(int sig)
{
  // No locks, logging, allocation, or store shutdown from a signal handler.
  terminate_tracees();
  _exit(128 + sig);
}

static void exit_all(void)
{
  if (getpid() != tracer_owner) return;
  // Persistence failures must not turn into a throwing atexit handler or a
  // successful checker exit. Always reap owned tracees, even after I/O failure.
  bool failed = false;
  try { if (snapshot_store) snapshot_store->shutdown(); }
  catch (const std::exception &error) {
    fprintf(stderr, "Snapshot shutdown failed: %s\n", error.what());
    failed = true;
  }
  try { if (metadata_store) metadata_store->shutdown(); }
  catch (const std::exception &error) {
    fprintf(stderr, "Metadata shutdown failed: %s\n", error.what());
    failed = true;
  }
  terminate_tracees();
  if (failed) _Exit(EXIT_FAILURE);
}

/* CPU mask each tracee inherited at fork. start_tracee pins the child to one
 * CPU for the whole startup prelude; this mask puts the original policy back
 * once the configured boundary is reached. */
static cpu_set_t tracee_startup_affinity[NP];

/* Floor of the tracer's own [stack] mapping, parsed once before any fork.
 * start_tracee's child scrubs the exec-retained stack region above it. */
static uintptr_t tracer_stack_floor = 0;
/* Pre-resolved path to tools/libdetsim_smallstack.so when ThreadStackKB > 0. */
static std::string g_smallstack_so_path;
static std::string g_smallstack_kb_env;
static std::string g_smallstack_preload_env;

/* The startup prelude runs real loader code on the host, and that code reads
 * the two remaining host interfaces that ptrace cannot see: CPUID (whose
 * CPUID(1):EBX result embeds the scheduling CPU's APIC id) and RDTSC.
 * start_tracee therefore starts the tracee with PR_TSC_SIGSEGV on one pinned
 * CPU, both surviving exec. This converts every prelude cycle-counter read
 * into a SIGSEGV ptrace stop that resume_startup_syscall() resolves here; a
 * fault from anything else is a tracee defect and fails closed. */
static bool emulate_startup_tsc_fault(pid_t pid)
{
  user_regs_struct regs{};
  if (ptrace(PTRACE_GETREGS, pid, nullptr, &regs) < 0)
    throw std::runtime_error("Cannot read registers of a TSC-faulted tracee");
  errno = 0;
  const long word =
      ptrace(PTRACE_PEEKDATA, pid, reinterpret_cast<void *>(regs.rip), nullptr);
  if (errno)
    throw std::runtime_error("Cannot decode a TSC-faulted tracee instruction");
  const unsigned prefix = static_cast<unsigned>(word) & 0xffffffu;
  unsigned length = 0;
  if ((prefix & 0xffffu) == 0x310fu)
    length = 2; /* rdtsc */
  else if (prefix == 0xf9010fu)
    length = 3; /* rdtscp */
  else
    return false;
  /* The modeled machine exposes no host cycle counter: every prelude TSC read
   * observes a fixed value, like the zeroed startup getrandom output. RDTSC
   * touches only EDX:EAX; RDTSCP additionally reports IA32_TSC_AUX in ECX. */
  regs.rax = 0;
  regs.rdx = 0;
  if (length == 3)
    regs.rcx = 0;
  regs.rip += length;
  ptrace_right(PTRACE_SETREGS, pid, nullptr, &regs);
  return true;
}

static int resume_startup_syscall(pid_t pid)
{
  ptrace_right(PTRACE_SYSCALL, pid, nullptr, nullptr);
  for (;;) {
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != pid)
      throw std::runtime_error("Cannot wait for tracee during configured startup prelude");
    if (!WIFSTOPPED(status)) {
      const std::string result = WIFEXITED(status) ?
          "exit status " + std::to_string(WEXITSTATUS(status)) :
          "signal " + std::to_string(WTERMSIG(status));
      throw std::runtime_error("Startup prelude ended with " + result +
          " before reaching the configured boundary; check RuntimeProfile startup_syscall/startup_syscalls");
    }
    if (WSTOPSIG(status) == PTRACE_TRAP_SIG) return status;
    if (WSTOPSIG(status) == SIGSEGV && emulate_startup_tsc_fault(pid)) {
      /* Deterministic TSC emulation consumed the fault; resume without
       * delivering SIGSEGV to the tracee. */
      ptrace_right(PTRACE_SYSCALL, pid, nullptr, nullptr);
      continue;
    }
    try {
      auto signal = sig::process(pid, status);
      if (!sig::should_continue(signal))
        throw std::runtime_error("tracee terminated by signal " + std::to_string(WSTOPSIG(status)));
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("Startup prelude did not reach configured RuntimeProfile boundary: ") + error.what());
    }
    ptrace_right(PTRACE_SYSCALL, pid, nullptr, nullptr);
  }
}

/* Extract one entire syscall, preserve its original effect */
syscall_info extract_one_syscall(pid_t pid)
{
  /* ptrace(2): When delivering system call traps, set bit 7 in the signal     *
   * number (i.e., deliver SIGTRAP|0x80). This makes it easy for the tracer to *
   * distinguish normal traps from those caused by a system call. */
  struct ptrace_syscall_info info;
  syscall_info ret = {}; /* Zero-initialize all fields */

  /* entry */
  resume_startup_syscall(pid);

  ptrace_right(PTRACE_GET_SYSCALL_INFO, pid, (void *)sizeof(info), &info);

  if (info.op != PTRACE_SYSCALL_INFO_ENTRY)
    throw std::runtime_error("Unexpected syscall phase before configured RuntimeProfile startup boundary");
  ret.nr = info.entry.nr;
  for (int i = 0; i < 6; i++)
    ret.args[i] = info.entry.args[i];

  // Thread ownership begins at exec, even in the trusted loader prelude.
  // The prelude must end before births; children cannot run outside the model.
  if (ret.nr == SYS_clone || ret.nr == SYS_clone3 || ret.nr == SYS_fork || ret.nr == SYS_vfork)
    throw std::runtime_error("RuntimeProfile startup boundary must precede thread creation");
  if (ret.nr == SYS_setpgid || ret.nr == SYS_setsid)
    throw std::runtime_error("Startup prelude cannot change the owned process group");
  if (ret.nr == SYS_set_tid_address) tracee_set_rdi(pid,0);
  // The execution environment exposes no rseq syscall, including the loader.
  // A successful initial registration followed by child ENOSYS breaks libc.
  if (ret.nr == SYS_rseq || ret.nr == SYS_set_robust_list || ret.nr == SYS_get_robust_list) {
    tracee_set_orig_rax(pid,-1);tracee_set_rax(pid,-1);
  }
  if (ret.nr == SYS_rt_sigprocmask) {
    if (ptmc_state.running_state.child[ptmc_state.cursor].threads.empty())
      adopt_thread_signal_mask(ptmc_state.cursor,pid);
    tracee_set_orig_rax(pid,-1);tracee_set_rax(pid,-1);
  }

  /* exit */
  resume_startup_syscall(pid);

  ptrace_right(PTRACE_GET_SYSCALL_INFO, pid, (void *)sizeof(info), &info);
  if (info.op != PTRACE_SYSCALL_INFO_EXIT)
    throw std::runtime_error("Unexpected syscall phase before configured RuntimeProfile startup boundary");
  ret.rval = info.exit.rval;

  if (ret.nr == SYS_set_robust_list) {
    ret.rval=emulate_set_robust_list(ptmc_state.cursor,pid,ret.args[0],ret.args[1]);
    tracee_set_rax(pid,ret.rval);
  } else if (ret.nr == SYS_get_robust_list) {
    ret.rval=emulate_get_robust_list(ptmc_state.cursor,pid,static_cast<int32_t>(ret.args[0]),ret.args[1],ret.args[2]);
    tracee_set_rax(pid,ret.rval);
  } else if (ret.nr == SYS_rseq) {
    ret.rval = -ENOSYS;
    tracee_set_rax(pid,ret.rval);
  } else if (ret.nr == SYS_rt_sigprocmask) {
    ret.rval=emulate_thread_sigprocmask(ptmc_state.cursor,pid,ret.args[0],ret.args[1],ret.args[2],ret.args[3]);
    tracee_set_rax(pid,ret.rval);
  } else if (ret.nr == SYS_set_tid_address) {
    if (static_cast<int64_t>(ret.rval)<0)
      throw std::runtime_error("Cannot detach startup clear_child_tid registration");
    tracee_set_rdi(pid,ret.args[0]);
    ret.rval=record_logical_clear_tid(ptmc_state.cursor,pid,ret.args[0]);
    tracee_set_rax(pid,ret.rval);
  } else if (ret.nr == SYS_getpid || ret.nr == SYS_gettid) {
    ret.rval=logical_process_id(ptmc_state.cursor);
    tracee_set_rax(pid,ret.rval);
  }
  /* getrandom */
  if (ret.nr == SYS_getrandom && ret.rval > 0)
  {
    const unsigned char zeros[4096]{};
    size_t remaining = size_t(ret.rval);
    if (remaining > ret.args[1])
      throw std::runtime_error("Invalid startup getrandom result length");
    uintptr_t address = ret.args[0];
    while (remaining) {
      size_t length = std::min(remaining, sizeof(zeros));
      if (!guest_write_exact(pid, reinterpret_cast<void*>(address), zeros, length))
        throw std::runtime_error("Cannot normalize startup getrandom output");
      address += length;
      remaining -= length;
    }
  }
  if (ret.nr == SYS_getcpu && ret.rval == 0)
  {
    const unsigned int zero = 0;
    for (int argument = 0; argument < 2; ++argument)
      if (ret.args[argument] &&
          !guest_write_exact(pid, reinterpret_cast<void*>(ret.args[argument]), &zero, sizeof(zero)))
        throw std::runtime_error("Cannot normalize startup getcpu output");
  }
  /* The startup fstat reports the real stdout identity: the pipe inode and
   * the wall-clock access, modification and change times. stdio reads only
   * the type and block size, so normalize the identifying fields the same
   * way the getrandom bytes are zeroed; otherwise the loaded stat image
   * survives in reused stack frames into every snapshot. */
  if (ret.nr == SYS_fstat && ret.rval == 0)
  {
    const unsigned char zeros[0x30]{};
    if (!guest_write_exact(pid, reinterpret_cast<void*>(ret.args[1] + 0x08), zeros, 8) ||
        !guest_write_exact(pid, reinterpret_cast<void*>(ret.args[1] + 0x48), zeros, sizeof(zeros)))
      throw std::runtime_error("Cannot normalize startup fstat output");
  }

  return ret;
}

/* Hand the host policies back once the boundary syscall is reached: the CPU
 * mask inherited at fork and a readable TSC. The mask rides on the reserved
 * scratch page, and both injections reuse the tracee's own boundary syscall
 * instruction, so no guest code has run since the prelude stop. */
static void restore_startup_host_policies(int index, pid_t pid)
{
  constexpr uintptr_t mask_scratch = 0x800;
  tracee_write_mem(pid, (void *)(scratch_page + mask_scratch),
                   &tracee_startup_affinity[index], sizeof(cpu_set_t));
  const int64_t affinity = tracee_do_syscall_in_place(
      pid, SYS_sched_setaffinity, 0, sizeof(cpu_set_t),
      scratch_page + mask_scratch, 0, 0, 0);
  if (affinity != 0)
    throw std::runtime_error("Cannot restore tracee CPU affinity after the pinned prelude");
  const int64_t tsc = tracee_do_syscall_in_place(
      pid, SYS_prctl, PR_SET_TSC, PR_TSC_ENABLE, 0, 0, 0, 0);
  if (tsc != 0)
    throw std::runtime_error("Cannot restore tracee TSC policy after the pinned prelude");
}

/* Zero the dead stack the prelude leaves below the boundary frame. The child
 * scrubbed the exec-inherited image before exec, so this region now holds the
 * prelude's own dead frames; they are deterministic in principle, but the
 * scrub keeps any future host-dependent prelude write out of the snapshot
 * identity instead of trusting that. The 128-byte red zone below RSP stays
 * untouched: leaf data there is preserved across plain syscalls. */
static void scrub_inherited_dead_stack(pid_t pid)
{
  std::vector<maps_item> items;
  {
    auto maps = fileutils::open_cfile("/proc/" + std::to_string(pid) + "/maps", "r");
    if (!maps)
      throw std::runtime_error("Cannot open tracee mappings for dead-stack scrub");
    get_maps_item(items, maps.get());
  }
  const maps_item *stack = nullptr;
  for (const auto &item : items)
    if (!strcmp(item.name, "[stack]")) { stack = &item; break; }
  if (!stack)
    throw std::runtime_error("Tracee has no main stack mapping to scrub");
  user_regs_struct regs{};
  if (ptrace(PTRACE_GETREGS, pid, nullptr, &regs) < 0)
    throw std::runtime_error("Cannot read tracee stack pointer for dead-stack scrub");
  if (regs.rsp <= stack->start || regs.rsp - 128 <= stack->start) return;
  const uintptr_t ceiling = regs.rsp - 128;
  const size_t length = ceiling - stack->start;
  const std::vector<uint8_t> zeros(length, 0);
  if (!guest_write_exact(pid, reinterpret_cast<void *>(stack->start),
                         zeros.data(), zeros.size()))
    throw std::runtime_error("Cannot scrub inherited dead stack below tracee frames");
}

static void init_tracee_state(int index)
{
  int pid = pids[index];
  int wstatus = 0;
  const auto& profile = detsim::runtime_profile();
  // A deterministic machine clock origin, configurable independently of the
  // target. Nonzero by default; this is not automatic elapsed-time advancement.
  ptmc_state.time[index] = {profile.initial_time_us / 1000000,
                           profile.initial_time_us % 1000000};
  const int stop_nr = detsim::startup_syscall_for_node(index);
  LOG_INFO("Startup prelude boundary: syscall %d (limit %zu)",
           stop_nr, profile.startup_syscall_limit);
  if (waitpid(pid, &wstatus, 0) != pid || !WIFSTOPPED(wstatus) || WSTOPSIG(wstatus) != SIGSTOP)
    throw std::runtime_error("Tracee failed to reach initial startup stop");
  /* tracee: stop at raise(SIGSTOP) */

  /* ptrace_right(PTRACE_SEIZE, pid, 0, 0); */
  ptrace_right(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL);

  /* skip execve */
  while (extract_one_syscall(pid).nr != SYS_execve)
    ;

  /* execve(2): after a successful execve, a SIGTRAP *
   * (instead of SIGTRAP | 0x80) will be sent to it  */
  ptrace_right(PTRACE_SYSCALL, pid, 0, 0);
  if (waitpid(pid, &wstatus, 0) != pid || !WIFSTOPPED(wstatus) || WSTOPSIG(wstatus) != SIGTRAP)
    throw std::runtime_error("Tracee failed to exec before configured RuntimeProfile startup boundary");
  if (profile.fixed_layout && !detsim::tracee_has_fixed_layout(pid))
    throw std::runtime_error("RuntimeProfile fixed_layout was not preserved across tracee exec");

  // exec replaced the old user image; adopt its inherited task mask before
  // executing the loader prelude through the same rt_sigprocmask model.
  ptmc_state.running_state.child[index]=tracee_state{};
  adopt_thread_signal_mask(index,pid);
  if (profile.disable_vdso) remove_vdso(pid);
  if (profile.deterministic_at_random && patch_at_random(pid) != 0)
    throw std::runtime_error("Cannot normalize tracee AT_RANDOM");

  bool reached = false;
  for (size_t count = 0; count < profile.startup_syscall_limit; ++count) {
    if (extract_one_syscall(pid).nr == stop_nr) { reached = true; break; }
  }
  if (!reached)
    throw std::runtime_error("Runtime startup syscall boundary was not reached");

  /* Preserve memory for parameters. Need recover registers *
   * for the original first syscall. */
  tracee_reserve_temp_page(pid);
  tracee_write_mem(pid, (void *)(scratch_page + 0xff0),
                   "\x0f\x05\x0f\x05\x0f\x05\x0f\x05", 8);
  restore_startup_host_policies(index, pid);
  scrub_inherited_dead_stack(pid);
  capture_process_kernel_state(pid,index);
  adopt_clear_child_tid(index,pid);
  adopt_thread_robust_list(index,pid);
}

/* prepare tracee for ptrace, and execve */
static void start_tracee(int id)
{
  if (detsim::runtime_profile().fixed_layout) {
    // Change only the forked tracee before exec. No parent personality or host
    // ASLR sysctl change; fail closed if the kernel refuses this profile.
    const long flags = syscall(SYS_personality, 0xffffffffUL);
    const long applied = flags < 0 ? -1 :
        syscall(SYS_personality, static_cast<unsigned long>(flags) | ADDR_NO_RANDOMIZE);
    const long verified = applied < 0 ? -1 : syscall(SYS_personality, 0xffffffffUL);
    if (verified < 0 || !(verified & ADDR_NO_RANDOMIZE)) {
      static constexpr char message[] = "Cannot establish RuntimeProfile fixed_layout before exec\n";
      (void)write(STDERR_FILENO, message, sizeof(message) - 1);
      _exit(125);
    }
  }
  /* Scrub the stack image this tracee will retain across exec. fork handed
   * the child the tracer's own stack, and exec rewrites only the top (argv,
   * environment, auxiliary vector); prelude frames that leave slots
   * uninitialized would preserve the per-run tracer garbage into every
   * snapshot. Zero from the [stack] mapping floor (bounded to 256KiB) up to
   * 128 bytes below the real stack pointer: everything below that line is
   * dead, while the red zone and this frame's call machinery stay live. The
   * child's own fixed path from here to exec leaves only deterministic
   * bytes behind. */
  {
    uintptr_t stack_pointer;
    asm("mov %%rsp, %0" : "=r"(stack_pointer));
    const uintptr_t ceiling = (stack_pointer - 128) & ~uintptr_t(0xf);
    const uintptr_t floor_limit = ceiling - 256 * 1024;
    const uintptr_t floor =
        tracer_stack_floor > floor_limit ? tracer_stack_floor : floor_limit;
    if (floor < ceiling)
      memset(reinterpret_cast<void *>(floor), 0, ceiling - floor);
  }
  /* Deterministic startup CPU/TSC policy. Both settings cross exec: the
   * prelude's CPUID(1) probes always observe CPU 0's APIC id, and every
   * prelude RDTSC raises SIGSEGV for emulate_startup_tsc_fault() to
   * normalize. The tracer restores both policies at the configured boundary
   * syscall. */
  {
    cpu_set_t pinned;
    CPU_ZERO(&pinned);
    CPU_SET(0, &pinned);
    if (prctl(PR_SET_TSC, PR_TSC_SIGSEGV) != 0 ||
        sched_setaffinity(0, sizeof(pinned), &pinned) != 0) {
      static constexpr char message[] =
          "Cannot establish deterministic startup CPU/TSC policy before exec\n";
      (void)write(STDERR_FILENO, message, sizeof(message) - 1);
      _exit(125);
    }
  }
  if (!tracee_native_cwd.empty() && chdir(tracee_native_cwd.c_str()) != 0) {
    static constexpr char message[] = "Cannot establish native tracee cwd before exec\n";
    (void)write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(125);
  }
  if (!g_smallstack_preload_env.empty() &&
      is_dynamically_linked(ptmc_state.tracee[id].executable)) {
    setenv("DETSIM_THREAD_STACK_KB", g_smallstack_kb_env.c_str(), 1);
    setenv("LD_PRELOAD", g_smallstack_preload_env.c_str(), 1);
  }
  signal(SIGINT, SIG_IGN);
  ptrace_right(PTRACE_TRACEME, 0, NULL, NULL);
  // detsim::ui::ui_printf("Will start executable %s\n",
  // ptmc_state.tracee[id].executable);
  if (log_fp != stdout)
    fclose(log_fp);
  raise(SIGSTOP);

  execv(ptmc_state.tracee[id].executable, ptmc_state.tracee[id].argv.data());

  perror("exec");
  _exit(127);
}

int state_initialization()
{
  clear_snapshot_thread_bindings();
  for (int node=0; node<NP; ++node) ptmc_state.tracee_image_dirty[node]=false;
  /* initialization for multiple process */
  // setpgid(0, pgid);
  setbuf(stdout, NULL);
  tracer_owner = getpid();
  // Construct before registering cleanup, so the singleton outlives this callback.
  snapshot_store = &StateStore::instance();
  metadata_store = &SysStateStore::instance();
  atexit(exit_all);
  signal(SIGTERM, exit_all);
  // signal(SIGINT, exit_all);

  // The cleanup wait set must include retained worker carriers, without
  // touching the shell, driver or another tracee. Publish groups atomically
  // with respect to our SIGTERM handler.
  sigset_t blocked, previous_mask;
  sigemptyset(&blocked);sigaddset(&blocked,SIGTERM);
  if (sigprocmask(SIG_BLOCK,&blocked,&previous_mask))
    throw std::runtime_error("Cannot protect tracee startup from SIGTERM");
  try {
    g_smallstack_so_path.clear();
    g_smallstack_kb_env.clear();
    g_smallstack_preload_env.clear();
    const int stack_kb = detsim::search::search_config().thread_stack_kb;
    if (stack_kb > 0) {
      namespace fs = std::filesystem;
      std::string candidate;
      if (const char *env_so = getenv("DETSIM_SMALLSTACK_SO"); env_so && *env_so) {
        candidate = env_so;
      } else {
        char exe_buf[PATH_MAX];
        ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
        if (exe_len > 0) {
          exe_buf[exe_len] = '\0';
          fs::path p = fs::path(exe_buf).parent_path() / "tools" / "libdetsim_smallstack.so";
          if (fs::exists(p)) candidate = p.string();
        }
        if (candidate.empty()) {
          fs::path p = fs::current_path() / "tools" / "libdetsim_smallstack.so";
          if (fs::exists(p)) candidate = p.string();
        }
      }
      if (!candidate.empty() && fs::exists(candidate)) {
        g_smallstack_so_path = candidate;
        g_smallstack_kb_env = std::to_string(stack_kb);
        const char *existing = getenv("LD_PRELOAD");
        g_smallstack_preload_env =
            (existing && *existing) ? (candidate + ":" + existing) : candidate;
        LOG_INFO("ThreadStackKB=%d: enabling %s", stack_kb, candidate.c_str());
      } else {
        LOG_WARN("ThreadStackKB=%d requested, but libdetsim_smallstack.so not found", stack_kb);
      }
    }
    /* Anchor the child's pre-exec stack scrub: parse the tracer's own main
     * stack mapping once, in the parent, so the fork child never needs file
     * I/O. */
    {
      auto maps = fileutils::open_cfile("/proc/self/maps", "r");
      if (!maps)
        throw std::runtime_error("Cannot open tracer mappings for startup stack scrub");
      std::vector<maps_item> items;
      get_maps_item(items, maps.get());
      for (const auto &item : items)
        if (!strcmp(item.name, "[stack]")) { tracer_stack_floor = item.start; break; }
      if (!tracer_stack_floor)
        throw std::runtime_error("Tracer has no main stack mapping for startup scrub");
    }
    for (int i=0;i<NP;++i) {
      /* The pinned prelude hands this mask back at the boundary syscall. */
      if (sched_getaffinity(0, sizeof(tracee_startup_affinity[i]),
                           &tracee_startup_affinity[i]) != 0)
        throw std::runtime_error("Cannot preserve tracee CPU affinity across the pinned startup prelude");
      const pid_t child=fork();
      if (child<0) throw std::runtime_error("Cannot fork tracee");
      if (!child) {
        if (setpgid(0,0) || prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=tracer_owner)
          _exit(126);
        if (sigprocmask(SIG_SETMASK,&previous_mask,nullptr)) _exit(126);
        start_tracee(i);
        _exit(127);
      }
      pids[i]=child;
      if (setpgid(child,child) && getpgid(child)!=child)
        throw std::runtime_error("Cannot isolate tracee process group");
    }
  } catch (...) {
    sigprocmask(SIG_SETMASK,&previous_mask,nullptr);
    throw;
  }
  if (sigprocmask(SIG_SETMASK,&previous_mask,nullptr))
    throw std::runtime_error("Cannot restore tracer signal mask after startup");

  detsim::ui::ui_printf("Instance #pid = %d\n", getpid());

  /* Initialize FdManagers and link to states */
  for (int i = 0; i < NP; i++)
  {
    ptmc_state.fd_managers[i] = std::make_shared<FdManager>();
    ptmc_state.fs_states[i].set_fd_manager(ptmc_state.fd_managers[i]);
    ptmc_state.sock_states[i].set_fd_manager(ptmc_state.fd_managers[i]);

  /* Initialize execution engine */
  exec::init_all();
  }

  /* here goes to first state */
  /* initialize tracees' state */
  for (int i = 0; i < NP; i++)
  {
    ptmc_state.cursor = i;
    init_tracee_state(i);
  }

  /* Record first sys_state. Notice that the syscall_info need no recording */
  struct syscall_info syscall_info[NP][MAX_THREADS_PER_PROCESS];
  memset(syscall_info, 0, sizeof(syscall_info));
  ptmc_state.cursor = -1;

  /* The tracees now exist in their final address layout. dwarf_init() ran
   * before them, so its main-image symbols still hold link-time vaddrs; rebase
   * them before the first sys_state is captured, and therefore before any
   * assertion, check or choice resolves a name. This must happen before
   * check_assertions() below: a PIE symbol observed through its link-time vaddr
   * misses the captured ranges. */
  dwarf_relocate_symbols();
  resolve_choose_point_callers();

  sys_state first_state(syscall_info, nullptr, false);
  first_state.model_identity = ptmc_state.model_identity;
  detsim::search::initialize_compatibility_manifest(first_state);
  /* This cut sits at the prelude boundary: the program's own code has not run
   * yet, so its globals are still zero and any pointer they hold is NULL. The
   * configured properties describe the program's execution, not the loader's
   * handover, so they are evaluated from the first transition onwards. */
  std::vector<std::string> failures;
  first_state.capture_user_state();
  first_state.abstract_hash =
      detsim::user_plugin::compute_abstract_state(first_state);
  first_state.has_abstract_hash = true;
  first_state.property_failed = false;
  first_state.commit_metadata();
  for (int node = 0; node < NP; ++node) {
    ptmc_state.initial_ts_hash[node] = first_state.ts_hash[node];
    ptmc_state.initial_boot_child[node] = first_state.child[node];
    ptmc_state.initial_cwd[node] = first_state.child[node].fs_state.get_cwd();
  }
  ptmc_state.running_state = first_state;
  for (int node=0; node<NP; ++node) ptmc_state.tracee_image_dirty[node]=false;
  return 0;
}
