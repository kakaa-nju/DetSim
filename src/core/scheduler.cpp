#include "scheduler.h"
#include "config.h"

#include "debug.h"
#include "net/emu.h"
#include "expr_eval.hpp"
#include "fs/fsstate.h"
#include "guest.h"
#include "monitor.h"
#include "proc_status.h"
#include "net/sockstate.h"
#include "state/state.h"
#include "state/resident_memory.h"
#include "state/state_store.h"
#include "state/state_store_packed.h"
#include "state/state_transition.h"
#include "state/transition_profile.h"
#include "search/audit.h"
#include "search/expand.h"
#include "search/search_config.h"
#include "user_plugin.h"
#include "state/sysstate_store.h"
#include "utils.h"
#include "state/soft_dirty_experiment.h"
#include "state/page_capture.h"
#include "state/page_restore_stats.h"

/* NCursesUI integration */
#include "ui/log_wrapper.h"
#include "ui/ncurses_ui.h"
#include <csignal>

// 外部声明：get_ncurses_ui 定义在 main.cpp
extern "C" detsim::ui::NCursesUI *get_ncurses_ui();

#include <array>
#include <assert.h>
#include <atomic>
#include <chrono>
#include <cmath> // for log, exp
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <nlohmann/json.hpp>
#include <queue>
#include <random>
#include <set>
#include <readline/readline.h>
#include <signal.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>

#define pids ptmc_state.pids
extern FILE *log_fp;
double start_time = 0.0;

void show_syscall_history();
/* For single step use. Should get hash from ptmc_state.sysstate_hash. *
 * So, after every run, include cmd_cont, should set *
 * ptmc_state.sysstate_hash as the ending state. */

void load(hash_type hash)
{
  if (hash == 0)
    hash = ptmc_state.running_state.ss_hash;
  sys_state s(hash);
  s.recover_running_state();
}

/* Forward declarations for status monitor */
static void stop_status_monitor();
static void poll_status_monitor();

int load_exec_store(TransitionAction action)
{
  int index = ptmc_state.cursor;
  // Save original state before attempting transition
  sys_state original_state = ptmc_state.running_state;
  sys_state s = original_state;

  if (action == TransitionAction::Normal && DISEXITED(s.status[index]))
  {
    detsim::ui::ui_printf(
        "Tracee #%d has exited with status %d. Please do something else.\n",
        index, DEXITSTATUS(s.status[index]));
    return 0;
  }
  else if (action == TransitionAction::Normal && DISCRASHED(s.status[index]))
  {
    detsim::ui::ui_printf(
        "Tracee #%d stopped for signal %s. Please do something else.\n", index,
        strsignal(DSTOPSIG(s.status[index])));
    return 0;
  }

  // The requested action decides the transition; a timeout step targets the
  // selected actor exactly like an automatic-search timeout action.
  const int thread = ptmc_state.current_thread_idx[index];
  const int req_thread = action == TransitionAction::Timeout ? thread :
                         (action == TransitionAction::CrashClean ||
                          action == TransitionAction::CrashPowerLoss) ? 0 : -1;
  TransitionResult result = state_transition(s, index, req_thread, action);
  poll_status_monitor();

  // Check if the current thread is blocked
  if (result.code == CKPT_DISCARD)
  {
    int thread_idx = ptmc_state.current_thread_idx[index];
    detsim::ui::ui_printf(
        "Thread %d is blocked (pending syscall). Use 'pending' for details, "
        "'thread N' to pick another actor, or 'si timeout' for a finite deadline.\n",
        thread_idx);
    // Restore to the original state before this si command
    // A blocked actor did not execute; retain the exact source state.
    ptmc_state.running_state = original_state;
    return -1;
  }

  if (result.property_violation != 0)
    detsim::ui::ui_printf("Reach illegal state.\n");

  return 0;
}
extern SSS state_set;
extern TSS state_tree;
extern int sigint_received;

// BFS records completed direct expansions while draining its saved queue. Only
// a whole successful, unbounded BFS proves those nodes' reachable closure was
// covered; its in-progress direct records are not a DFS subtree proof.
static constexpr int kExpandedUnbounded = std::numeric_limits<int>::max();
static std::unordered_map<hash_type, int> expanded_remaining;
static std::unordered_set<hash_type> fully_covered;

struct SearchCoverage
{
  bool depth_cut = false;
  void merge(const SearchCoverage& child) { depth_cut |= child.depth_cut; }
};
// The result belongs to this exact bounded query. A larger-depth result is not
// substituted: even a completed enumeration may have found a cutoff below it.
static std::unordered_map<hash_type, std::unordered_map<int, SearchCoverage>> dfs_coverage;

static int expanded_budget(hash_type hash)
{
  const auto found = expanded_remaining.find(hash);
  return found == expanded_remaining.end() ? -1 : found->second;
}

static void record_expanded(hash_type hash, int remaining)
{
  auto [position, inserted] = expanded_remaining.try_emplace(hash, remaining);
  if (!inserted && remaining > position->second)
    position->second = remaining;
}

static bool all_discovered_fully_expanded()
{
  for (hash_type hash : state_set)
    if (expanded_budget(hash) != kExpandedUnbounded)
      return false;
  return true;
}

static void clear_search_bookkeeping()
{
  state_set.clear();
  expanded_remaining.clear();
  fully_covered.clear();
  dfs_coverage.clear();
}

/* A search command normally continues from whatever the session already knows:
 * coverage memos, the queue, and the state tree carry over. Comparing two
 * searches of the same root inside one process (the only way to compare state
 * identities, which are host-salted per process) needs each command to start
 * from an empty bookkeeping state instead. Opt-in, default off. */
static bool search_isolation()
{
  static const bool isolated = [] {
    const char *value = std::getenv("DETSIM_SEARCH_ISOLATE");
    return value && *value && std::strcmp(value, "0") != 0;
  }();
  return isolated;
}

static void reset_search_session_if_isolated()
{
  if (!search_isolation())
    return;
  /* Re-enter the state the session started from, so repeated commands explore
   * the same root instead of continuing from wherever the previous one ended.
   * That is what makes two searches in one process comparable: state identities
   * carry a per-process host salt, so only same-process runs share them. */
  static hash_type session_root = 0;
  if (!session_root)
    session_root = ptmc_state.running_state.ss_hash;
  else
    load(session_root);
  clear_search_bookkeeping();
  state_tree.clear();
  StateStore::instance().queue_clear();
}

#include <sys/time.h>
static double gettime()
{
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return tv.tv_sec + tv.tv_usec / 1000000.0;
}


/* ======================================================================
 * Status Monitor - Real-time statistics display
 * ====================================================================== */

/* Global statistics for status monitor */
static std::atomic<size_t> g_traces_searched{0};
static std::atomic<size_t> g_states_searched{0};
static std::atomic<size_t> g_states_new{0};
static std::atomic<size_t> g_queue_size{0};
static std::atomic<double> g_start_time{0.0};
static bool g_monitor_running = false;
static double g_next_status_update = 0;

/* Depth tracking for depth vs states analysis */
static std::atomic<size_t> g_max_depth_recorded{0}; // Maximum depth seen so far
static FILE *g_depth_stat_file = nullptr; // File for depth-statistics output
static std::mutex g_depth_stat_mutex;     // Mutex for file access

/* Data points for exponential fitting: (depth, total_states) */
static std::vector<std::pair<double, double>> g_depth_data_points;
static std::mutex g_depth_data_mutex;

/* Exponential fit parameters: states = a * exp(b * depth) */
static double g_fit_a = 0.0; // coefficient
static double g_fit_b = 0.0; // exponent
static std::mutex g_fit_mutex;

/* Store statistics structure for status display */
struct StoreStats
{
  size_t l1_usage = 0;
  size_t l1_cap = 0;
  size_t l2_usage = 0;
  size_t l2_cap = 0;
  size_t l1_entries = 0;
  size_t l2_entries = 0;
  size_t io_queue_size = 0;
  size_t io_queue_cap = 0;
  size_t prefetch_queue_size = 0;
  double hit_rate = 0.0;
  size_t prefetch_issued = 0;
  size_t prefetch_hits = 0;
  size_t evict_calls = 0;
  size_t evict_bytes = 0;
};

/* Perform exponential fit: y = a * exp(b * x)
 * Returns true if fit succeeds, false otherwise */
static bool
exponential_fit(const std::vector<std::pair<double, double>> &points,
                double &out_a, double &out_b)
{
  if (points.size() < 3)
    return false; // Need at least 3 points

  size_t n = points.size();
  double sum_x = 0.0, sum_y = 0.0, sum_xy = 0.0, sum_x2 = 0.0;

  // Use log-linear fit: ln(y) = ln(a) + b*x
  for (const auto &p : points)
  {
    double x = p.first;
    double y_log = log(p.second);
    sum_x += x;
    sum_y += y_log;
    sum_xy += x * y_log;
    sum_x2 += x * x;
  }

  double denom = n * sum_x2 - sum_x * sum_x;
  if (fabs(denom) < 1e-10)
    return false; // Avoid division by zero

  out_b = (n * sum_xy - sum_x * sum_y) / denom;
  double a_log = (sum_y - out_b * sum_x) / n;
  out_a = exp(a_log);

  return true;
}

/* Update fit with new data point */
static void update_depth_fit(size_t depth, size_t total_states)
{
  std::lock_guard<std::mutex> lock(g_depth_data_mutex);
  g_depth_data_points.push_back(
      {static_cast<double>(depth), static_cast<double>(total_states)});

  // Keep only last 50 points for local fitting
  if (g_depth_data_points.size() > 50)
  {
    g_depth_data_points.erase(g_depth_data_points.begin());
  }

  double a, b;
  if (exponential_fit(g_depth_data_points, a, b))
  {
    std::lock_guard<std::mutex> fit_lock(g_fit_mutex);
    g_fit_a = a;
    g_fit_b = b;
  }
}

/* Performance diagnostics */
static std::atomic<uint64_t> g_save_time_us{0};    // Total state save time
static std::atomic<uint64_t> g_restore_time_us{0}; // Total state restore time
static std::atomic<uint64_t> g_syscall_time_us{
    0};                                        // Total syscall execution time
static std::atomic<size_t> g_save_count{0};    // Number of saves
static std::atomic<size_t> g_restore_count{0}; // Number of restores

/* Calculate real depth from state_tree by backtracking to root
 * This is the actual path length from current state to initial state */
static size_t calculate_state_depth(hash_type current_hash)
{
  if (current_hash == 0)
    return 0;

  size_t depth = 0;
  hash_type hash = current_hash;

  /* Use a simple visited set to prevent infinite loops (shouldn't happen in
   * tree) */
  std::unordered_set<hash_type> visited;

  while (state_tree.count(hash) && visited.insert(hash).second)
  {
    auto &parent_info = state_tree[hash];
    hash = std::get<0>(parent_info);
    if (hash == 0)
      break; // Reached root
    depth++;
  }

  return depth;
}

/* Format bytes to human readable */
static std::string format_bytes(size_t bytes)
{
  const char *units[] = {"B", "KB", "MB", "GB"};
  int unit = 0;
  double size = bytes;
  while (size >= 1024 && unit < 3)
  {
    size /= 1024;
    unit++;
  }
  char buf[32];
  snprintf(buf, sizeof(buf), "%.1f%s", size, units[unit]);
  return std::string(buf);
}

/* ANSI escape codes */
#define ANSI_HIDE_CURSOR "\033[?25l"
#define ANSI_SHOW_CURSOR "\033[?25h"
#define ANSI_CLEAR_LINE "\033[2K"
#define ANSI_MOVE_UP "\033[A"
#define ANSI_MOVE_DOWN "\033[B"
#define ANSI_SAVE_CURSOR "\033[s"
#define ANSI_RESTORE_CURSOR "\033[u"
#define ANSI_MOVE_TO_ROW(r) "\033[" #r ";1H"

/* Status monitor thread - updates display every second */
/* Helper: Collect store statistics for status display */
static void collect_store_stats(struct StoreStats &out)
{
  auto &store = StateStore::instance();
  auto stats = store.get_stats();

  out.l1_usage = store.get_l1_usage();
  out.l1_cap = store.get_l1_capacity();
  out.l2_usage = store.get_l2_usage();
  out.l2_cap = store.get_l2_capacity();
  out.l1_entries = store.get_l1_entry_count();
  out.l2_entries = store.get_l2_entry_count();
  out.io_queue_size = store.get_io_queue_size();
  out.io_queue_cap = store.get_io_queue_capacity();
  out.prefetch_queue_size = store.get_prefetch_queue_size();
  out.hit_rate = stats.hit_rate();
  out.prefetch_issued = stats.prefetch_issued;
  out.prefetch_hits = stats.prefetch_hits;
  out.evict_calls = stats.evict_calls;
  out.evict_bytes = stats.evict_bytes;
}

/* Helper: Update depth statistics tracking */
static void update_depth_statistics(size_t depth, size_t total_searched)
{
  size_t current_max_depth = g_max_depth_recorded.load();

  if (depth > current_max_depth && total_searched > 0)
  {
    if (g_max_depth_recorded.compare_exchange_weak(current_max_depth, depth))
    {
      std::lock_guard<std::mutex> lock(g_depth_stat_mutex);
      if (g_depth_stat_file)
      {
        fprintf(g_depth_stat_file, "%zu %zu\n", depth, total_searched);
        fflush(g_depth_stat_file);
      }
      update_depth_fit(depth, total_searched);
    }
  }
}

/* Helper: Calculate subsystem memory usage */
static void calculate_subsystem_stats(size_t &sock_state_total, size_t &fs_state_total)
{
  sock_state_total = 0;
  fs_state_total = 0;
  for (int i = 0; i < NP; i++)
  {
    sock_state_total += ptmc_state.sock_states[i].sockets().size();
    sock_state_total += ptmc_state.sock_states[i].udp_recv_buffers().size();
  }
}

/* Helper: Format time as HH:MM:SS */
static void format_time(double elapsed, int &hours, int &minutes, int &seconds)
{
  hours = (int)(elapsed / 3600);
  minutes = ((int)elapsed % 3600) / 60;
  seconds = (int)elapsed % 60;
}

/* Helper: Update NCursesUI status display */
static void update_ui_status(detsim::ui::NCursesUI *ui, const struct StoreStats &stats,
                             double elapsed, size_t depth, size_t queue_size,
                             size_t state_tree_size, size_t total_sysstates,
                             size_t unique_states, size_t sock_state_total,
                             size_t fs_state_total, size_t state_queue_internal)
{
  char buf[256];
  int hours, minutes, seconds;
  format_time(elapsed, hours, minutes, seconds);

  double l1_pct = stats.l1_cap > 0 ? 100.0 * stats.l1_usage / stats.l1_cap : 0;
  double l2_pct = stats.l2_cap > 0 ? 100.0 * stats.l2_usage / stats.l2_cap : 0;
  double states_per_sec = elapsed > 0 ? g_states_searched.load() / elapsed : 0;

  /* Line 1: Progress stats */
  snprintf(buf, sizeof(buf),
           "Searched: %zu | Unique: %zu | Depth: %zu | Queued: %zu | "
           "%.1f/s | %02d:%02d:%02d",
           g_states_searched.load(), unique_states, depth, queue_size,
           states_per_sec, hours, minutes, seconds);
  ui->set_status_line(1, buf);

  /* Line 2: Worker queues & prefetch stats */
  snprintf(
      buf, sizeof(buf),
      "IO: %zu/%zu | Prefetch: %zu Q(%lu/%lu H) | Tree: %zu | Sys: %zu",
      stats.io_queue_size, stats.io_queue_cap, stats.prefetch_queue_size,
      stats.prefetch_issued, stats.prefetch_hits, state_tree_size,
      total_sysstates);
  ui->set_status_line(2, buf);

  /* Line 3: Cache L1 & L2 with hit rate */
  snprintf(
      buf, sizeof(buf),
      "L1: %s/%s (%.0f%%) [%zu] | L2: %s/%s (%.0f%%) [%zu] | Hit: %.1f%%",
      format_bytes(stats.l1_usage).c_str(), format_bytes(stats.l1_cap).c_str(), l1_pct,
      stats.l1_entries, format_bytes(stats.l2_usage).c_str(),
      format_bytes(stats.l2_cap).c_str(), l2_pct, stats.l2_entries, stats.hit_rate);
  ui->set_status_line(3, buf);

  /* Line 4: Eviction & subsystem stats */
  snprintf(buf, sizeof(buf),
           "Evict: %lu (%s) | Sock: %zu | FS: %zu | SQueue: %zu",
           stats.evict_calls, format_bytes(stats.evict_bytes).c_str(),
           sock_state_total, fs_state_total, state_queue_internal);
  ui->set_status_line(4, buf);

  /* Line 5: State stats */
  snprintf(buf, sizeof(buf), "Error Bound: %d", ptmc_state.error_bound);
  ui->set_status_line(5, buf);

  /* Line 6: Logical thread/pending summary; details are in the `pending` command. */
  int runnable = 0, waiting = 0, ready = 0, retry = 0;
  for (int process = 0; process < NP; ++process) {
    if (DISDEAD(ptmc_state.status[process])) continue;
    const auto &threads = ptmc_state.running_state.child[process].threads;
    if (threads.empty()) {
      ++runnable;
      continue;
    }
    for (const auto &thread : threads) {
      if (!thread.alive) continue;
      if (!thread.pending_syscall) {
        ++runnable;
      } else if (thread.pending_syscall->phase == PendingPhase::Waiting) {
        ++waiting;
      } else if (thread.pending_syscall->phase == PendingPhase::Ready) {
        ++ready;
      } else {
        ++retry;
      }
    }
  }
  snprintf(buf, sizeof(buf),
           "Threads: runnable=%d waiting=%d ready=%d retry=%d | 'pending' for details",
           runnable, waiting, ready, retry);
  ui->set_status_line(6, buf);
  refresh_thread_panel();
}

/* Helper: Print text status to console */
static void print_text_status(const struct StoreStats &stats, double elapsed,
                              size_t depth, size_t queue_size, size_t total_sysstates,
                              size_t unique_states)
{
  static time_t last_status_time = 0;
  time_t current_time = time(NULL);

  /* Only print every 10 seconds to avoid spamming logs */
  if (current_time - last_status_time < 10)
    return;

  last_status_time = current_time;

  int hours, minutes, seconds;
  format_time(elapsed, hours, minutes, seconds);
  double states_per_sec = elapsed > 0 ? g_states_searched.load() / elapsed : 0;
  double l1_pct = stats.l1_cap > 0 ? 100.0 * stats.l1_usage / stats.l1_cap : 0;
  double l2_pct = stats.l2_cap > 0 ? 100.0 * stats.l2_usage / stats.l2_cap : 0;

  /* Line 1: Basic stats */
  printf("[STATUS] States: %zu searched | %zu unique | %zu queued | "
         "Depth: %zu | %.1f states/s\n",
         g_states_searched.load(), unique_states, queue_size, depth,
         states_per_sec);

  /* Line 2: Worker queues */
  printf("[STATUS] Queues: IO=[%zu/%zu] | Prefetch=[%zu]\n",
         stats.io_queue_size, stats.io_queue_cap, stats.prefetch_queue_size);

  /* Line 3: Cache L1 */
  printf("[STATUS] L1 Hot: %s / %s (%.1f%%) | %zu entries\n",
         format_bytes(stats.l1_usage).c_str(), format_bytes(stats.l1_cap).c_str(),
         l1_pct, stats.l1_entries);

  /* Line 4: Cache L2 */
  printf("[STATUS] L2 Warm: %s / %s (%.1f%%) | %zu entries\n",
         format_bytes(stats.l2_usage).c_str(), format_bytes(stats.l2_cap).c_str(),
         l2_pct, stats.l2_entries);

  /* Line 5: Time */
  printf("[STATUS] Elapsed: %02d:%02d:%02d | Total SysStates: %zu\n",
         hours, minutes, seconds, total_sysstates);

  /* Line 6: Mode */
  const char *mode_str = "DFS";
  if (ptmc_state.mode == PTMC_STATE::MODE_RAND)
    mode_str = "RAND";
  else if (ptmc_state.mode == PTMC_STATE::MODE_DFS)
    mode_str = "DFS";
  else if (ptmc_state.mode == PTMC_STATE::MODE_BFS)
    mode_str = "BFS";
  printf("[STATUS] Mode: %s | Auto: %s | SIGINT: %s\n", mode_str,
         is_auto_mode() ? "ON" : "OFF", sigint_received ? "YES" : "NO");

  /* Line 7: Process status */
  int running = 0, exited = 0;
  for (int i = 0; i < NP; i++)
  {
    if (DISDEAD(ptmc_state.status[i]))
      exited++;
    else
      running++;
  }
  printf("[STATUS] Processes: %d running | %d exited | Current: %d\n",
         running, exited, ptmc_state.cursor);

  /* Line 8: Current hash */
  printf("[STATUS] Current: %016lx\n", ptmc_state.running_state.ss_hash);
  fflush(stdout);
}

// Inspect mutable exploration state only on the exploration thread, after a
// completed transition. Telemetry cannot race snapshots or delay completion.
static void poll_status_monitor()
{
  if (!g_monitor_running) return;
  const double now = gettime();
  if (now < g_next_status_update) return;
  g_next_status_update = now + 1.0;
  detsim::ui::NCursesUI *ui = get_ncurses_ui();
  struct StoreStats stats;
  collect_store_stats(stats);

  double elapsed = gettime() - g_start_time.load();
  size_t total_sysstates = state_set.size();
  size_t unique_states = g_states_new.load();
  size_t queue_size = g_queue_size.load();
  size_t depth = calculate_state_depth(ptmc_state.running_state.ss_hash);

  update_depth_statistics(depth, g_states_searched.load());

  size_t sock_state_total, fs_state_total;
  calculate_subsystem_stats(sock_state_total, fs_state_total);

  size_t state_tree_size = state_tree.size();
  size_t state_queue_internal = StateStore::instance().queue_size();

  if (ui)
  {
    update_ui_status(ui, stats, elapsed, depth, queue_size,
                     state_tree_size, total_sysstates, unique_states,
                     sock_state_total, fs_state_total, state_queue_internal);
  }
  else
  {
    print_text_status(stats, elapsed, depth, queue_size, total_sysstates, unique_states);
  }

}

static void start_status_monitor()
{
  g_monitor_running = true;
  g_start_time = gettime();
  g_next_status_update = g_start_time.load() + 0.5;
  g_max_depth_recorded = 0;
  detsim::profile::reset();
}

static void stop_status_monitor()
{
  g_monitor_running = false;

  /* Clear depth data points for next run */
  {
    std::lock_guard<std::mutex> data_lock(g_depth_data_mutex);
    g_depth_data_points.clear();
  }
  {
    std::lock_guard<std::mutex> fit_lock(g_fit_mutex);
    g_fit_a = 0.0;
    g_fit_b = 0.0;
  }
  g_max_depth_recorded = 0;

}

// Search failures must finish telemetry before main catches the exception.
// Existing explicit stops retain their reporting order on normal/early exits.
class StatusMonitorScope
{
public:
  StatusMonitorScope() { start_status_monitor(); }
  ~StatusMonitorScope()
  {
    if (g_monitor_running)
      stop_status_monitor();
  }
  StatusMonitorScope(const StatusMonitorScope &) = delete;
  StatusMonitorScope &operator=(const StatusMonitorScope &) = delete;
};

// Search UI selection need not end at an exited state. Keep only the first
// actual incoming edge to an all-exited result, without retaining its snapshot.
struct SearchExitedReceipt
{
  hash_type source;
  hash_type target;
  int process;
  int thread;
  int choice;
  TransitionAction action;
  std::array<int, NP> exit_codes;
};

static void remember_search_exited(std::optional<SearchExitedReceipt>& receipt,
                                   hash_type source,const ActorAction& actor,
                                   const TransitionResult& result)
{
  if (receipt || result.code==CKPT_DISCARD || result.property_violation ||
      result.new_state.property_failed)
    return;
  for (int process=0;process<NP;++process)
    if (!DISEXITED(result.new_state.status[process]))
      return;
  SearchExitedReceipt incoming{source,result.new_state.ss_hash,actor.process,
      actor.thread,actor.action==TransitionAction::Timeout ? DETSIM_CHOICE_TIMEOUT :
          (ptmc_state.n_choose ? ptmc_state.choose : -1),actor.action,{}};
  for (int process=0;process<NP;++process)
    incoming.exit_codes[process]=DEXITSTATUS(result.new_state.status[process]);
  receipt=incoming;
}

static void report_search_exited(const std::optional<SearchExitedReceipt>& receipt)
{
  if (!receipt || sigint_received)
    return;
  char source[17],target[17];
  snprintf(source,sizeof(source),HASH_FORMAT,receipt->source);
  snprintf(target,sizeof(target),HASH_FORMAT,receipt->target);
  const nlohmann::json value={
      {"schema",1},{"source",source},{"target",target},
      {"process",receipt->process},{"thread",receipt->thread},
      {"choice",receipt->choice},
      {"action",receipt->action==TransitionAction::Timeout ? "timeout" : "normal"},
      {"exit_codes",receipt->exit_codes}};
  detsim::ui::ui_printf("SEARCH_EXITED %s\n",value.dump().c_str());
}

EnumerationKind classify_enumeration(const sys_state& source,
    const std::vector<ActorAction>& actors, bool may_expand)
{
  if (source.property_failed) return EnumerationKind::Violation;
  if (actors.empty()) return EnumerationKind::Terminal;

  if (!may_expand) return EnumerationKind::DepthCut;
  return EnumerationKind::Expanded;
}

EnumerationSummary enumerate_state(const sys_state& source, bool may_expand,
                                   const EdgeCallback& callback)
{
  detsim::resident::Scope controlled_execution;
  /* This API owns its choice policy independently of the invoking UI command.
   * In particular a persistent worker has no stdin, and a previous RAND command
   * must not replace explicit saved-actor presets with random choices. */
  struct PresetChoiceScope {
    int previous_auto = auto_mode;
    decltype(ptmc_state.mode) previous_mode = ptmc_state.mode;
    PresetChoiceScope() { auto_mode = 1; ptmc_state.mode = PTMC_STATE::MODE_BFS; }
    ~PresetChoiceScope() { auto_mode = previous_auto; ptmc_state.mode = previous_mode; }
  } choice_scope;
  detsim::search::ExpandOptions expand_opts;
  expand_opts.is_cycle_target = [&](hash_type h) { return h == source.ss_hash; };
  detsim::search::Expansion expansion(source, may_expand, expand_opts);
  if (!expansion.expanded()) return {expansion.kind(), 0, false};
  if (!callback) throw std::runtime_error("Single-state expansion requires an edge callback");
  uint64_t emitted = 0;
  TransitionResult result;
  int choice = -1;
  int cardinality = 0;
  while (expansion.next(result, choice, cardinality))
  {
    if (!result.new_state.ss_hash)
      throw std::runtime_error("Single-state expansion produced no target identity");
    const bool violation = result.property_violation || result.new_state.property_failed;
    callback(expansion.current_actor(), choice, cardinality, result);
    ++emitted;
    if (violation) return {EnumerationKind::Violation, emitted, expansion.ample_pruned()};
  }
  // A failed final restore is a worker failure, never a successful Done receipt.
  load(source.ss_hash);
  return {EnumerationKind::Expanded, emitted, expansion.ample_pruned()};
}

/* auto mode: */
/**
 * @brief Execute Breadth-First Search (BFS) state space exploration
 *
 * This function implements BFS exploration:
 * 1. Initialize statistics and reset StateStore
 * 2. Add initial state to queue
 * 3. While queue not empty:
 *    - Pop state from queue
 *    - For each alive process:
 *      - Execute state transition
 *      - If new state found, add to queue
 *    - Check for illegal states
 * 4. Report final statistics
 *
 * @return 0 on completion, 1 if stopped early
 */
int exec_bfs()
{
  detsim::resident::Scope controlled_execution;
  reset_search_session_if_isolated();
  g_save_count = 0; g_save_time_us = 0; g_restore_time_us = 0;
  std::optional<SearchExitedReceipt> exited_receipt;
  ptmc_state.mode = PTMC_STATE::MODE_BFS;
  start_time = gettime();
  srand(time(NULL));
  std::optional<sys_state> state_fetched = std::nullopt;

  /* Statistics for this execution only */
  size_t states_searched_this_run = 0;
  size_t states_new_this_run = 0;

  /* Reset StateStore statistics for this run */
  StateStore::instance().reset_stats();
  StateStore::instance().enable_prefetch(100);

  /* Initialize global statistics */
  g_states_searched = 0;
  g_states_new = 0;
  g_queue_size = 0;

  const auto& initial = ptmc_state.running_state;
  const hash_type root_hash = initial.ss_hash;
  std::unordered_set<hash_type> queued;
  queued.insert(initial.ss_hash);
  StateStore::instance().queue_clear();
  state_queue_append(ptmc_state.running_state);

  /* Check if this is a new state or was already in state_set */
  if (!state_set.count(initial.ss_hash))
  {
    states_new_this_run++;
  }
  state_set.emplace(initial.ss_hash);
  states_searched_this_run++;

  /* Update global stats */
  g_states_searched = states_searched_this_run;
  g_states_new = states_new_this_run;

  ptmc_state.n_choose = 0;
  ptmc_state.choose = 0;

  /* Start status monitor in auto mode */
  StatusMonitorScope status_monitor;

  auto report_work = []() {
    detsim::ui::ui_printf(
        "SEARCH_WORK {\"transitions\":%zu,\"restore_us\":%llu,\"capture_check_commit_us\":%llu}\n",
        g_save_count.load(), static_cast<unsigned long long>(g_restore_time_us.load()),
        static_cast<unsigned long long>(g_save_time_us.load()));
    detsim::profile::report("TRANSITION_PROFILE");
  };

  auto stop_for_violation = [&]() {
    stop_status_monitor();
    detsim::ui::ui_printf("Stopped for illegal state. Searched for %zu "
                          "sys_states (new: %zu)\n",
                          states_searched_this_run, states_new_this_run);
    show_syscall_history();
    double time_used = gettime() - start_time;
    detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                          time_used, states_searched_this_run / time_used);
    StateStore::instance().print_stats();
    report_work();
    detsim::search::audit::summary("bfs", -1, root_hash, states_searched_this_run,
                                  state_set.size(), "Violation", state_set);
    return 1;
  };

  /* until no state in queue */
  uint64_t ample_pruned_states = 0;
  int loop_count = 0;
  while (true)
  {
    loop_count++;
    if (loop_count % 100 == 0)
    {
      LOG_TRACE("BFS loop %d, queue_size=%zu, searched=%zu", loop_count,
                StateStore::instance().queue_size(), states_searched_this_run);
    }

    state_fetched = state_queue_extract();
    if (!state_fetched.has_value())
    {
      LOG_TRACE("BFS: queue empty, exiting loop. Total searched: %zu",
                states_searched_this_run);
      break;
    }
    // A duplicate queue entry (for example a self-loop) is already covered by
    // an expansion recorded while this search was running.
    if (expanded_budget(state_fetched->ss_hash) == kExpandedUnbounded)
      continue;
    if (state_fetched->property_failed)
      return stop_for_violation();
    const auto& s = state_fetched.value();
    for (int j = 0; j < NP; j++)
      ptmc_state.status[j] = s.status[j];

    for (int j = 0; j < NP; j++)
      if (s.ts_hash[j] == 0)
        LOG_CRIT("Child state hash is 0 for tracee %d. This should not "
                 "happen if the state is properly saved.",
                 j);

    detsim::search::ExpandOptions expand_opts;
    expand_opts.is_cycle_target = [&](hash_type h) { return state_set.count(h) > 0; };
    detsim::search::Expansion expansion(s, true, expand_opts);
    if (expansion.expanded())
    {
      TransitionResult result;
      int choice = -1, cardinality = 0;
      while (expansion.next(result, choice, cardinality))
      {
        poll_status_monitor();
        g_save_time_us += result.save_time.count();
        g_restore_time_us += result.restore_time.count();
        g_save_count++;
        states_searched_this_run++;
        g_states_searched = states_searched_this_run;

        int check_result = result.property_violation;
        if (check_result != 0)
          return stop_for_violation();

        remember_search_exited(exited_receipt, s.ss_hash,
                               expansion.current_actor(), result);

        if (result.code != CKPT_DISCARD)
        {
          const hash_type successor = result.new_state.ss_hash;
          bool is_new = !state_set.count(successor);
          if (is_new)
          {
            state_set.emplace(successor);
            states_new_this_run++;
          }
          // A DFS or random walk may have discovered this identity without
          // expanding it. Enqueue it even when it is not new to state_set.
          if (check_result == 0 &&
              expanded_budget(successor) != kExpandedUnbounded &&
              queued.insert(successor).second)
            state_queue_append(result.new_state);
        }
      }
      if (expansion.ample_pruned())
        ++ample_pruned_states;
    }
    // Every actor and every discovered choice of this configuration was
    // enumerated (a terminal state enumerates the empty set), so the state is
    // fully expanded for the coverage receipt.
    record_expanded(state_fetched->ss_hash, kExpandedUnbounded);

    /* Update global statistics for monitor */
    g_states_searched = states_searched_this_run;
    g_states_new = states_new_this_run;
    g_queue_size = StateStore::instance().queue_size();

    if (sigint_received)
    {
      stop_status_monitor();
      detsim::ui::ui_printf("Program received signal SIGINT, Interrupt.\n");
      /* Wait for pending StateStore writes to complete to ensure data
       * consistency */
      detsim::ui::ui_printf("Flushing pending state writes...\n");
      StateStore::instance().wait_for_completion();
      /* Flush StateStorePacked index */
      StateStorePacked::instance().flush_index();
      /* Flush SysStateStore index to merge incremental entries */
      SysStateStore::instance().flush_index();
      detsim::ui::ui_printf(
          "Searched for %zu sys_states (new: %zu), total unique: %zu\n",
          states_searched_this_run, states_new_this_run, state_set.size());
      if (ptmc_state.running_state.ss_hash == 0)
        LOG_CRIT("Current state hash is 0. This should not happen if states "
                 "are properly saved.");
      show_syscall_history();
      stop_status_monitor();
      double time_used = gettime() - start_time;
      detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                            time_used, states_searched_this_run / time_used);
      StateStore::instance().print_stats();
      report_work();
      sigint_received = 0;
      clear_search_bookkeeping();
      return 0;
    }
  }
  stop_status_monitor();
  if (all_discovered_fully_expanded())
    fully_covered.insert(state_set.begin(), state_set.end());
  if (!all_discovered_fully_expanded())
    detsim::ui::ui_printf(
        "Search coverage incomplete; Searched for %zu sys_states (new: %zu), total unique: %zu\n",
        states_searched_this_run, states_new_this_run, state_set.size());
  else
    detsim::ui::ui_printf(
        "Complete explore all %zu sys_states (new: %zu), total unique: %zu\n",
        states_searched_this_run, states_new_this_run, state_set.size());
  show_syscall_history();
  double time_used = gettime() - start_time;
  detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n", time_used,
                        states_searched_this_run / time_used);
  StateStore::instance().print_stats();
  if (ample_pruned_states > 0 ||
      detsim::search::search_config().por == detsim::search::PorMode::Ample)
    detsim::ui::ui_printf("SEARCH_POR {\"ample_pruned\":%llu}\n",
                          static_cast<unsigned long long>(ample_pruned_states));
  report_work();
  report_search_exited(exited_receipt);
  detsim::search::audit::summary("bfs", -1, root_hash, states_searched_this_run,
                                state_set.size(),
                                all_discovered_fully_expanded() ? "Complete" : "Bounded",
                                state_set);
  return 0;
}

static int states_searched_this_run = 0;
static int states_new_this_run = 0;

/* The DFS child frame takes ownership of the successor it just captured instead
 * of reopening it from SysStateStore.
 *
 * off    -- reopen the successor instead of handing it over (bisection / oracle).
 *           Ancestors still retain their captured state; the stack depth, not
 *           the number of states, bounds that memory.
 * on     -- hand the captured state over
 * verify -- do both: reopen the successor and prove that it is the same product
 *           state before handing the captured one over. Any semantic drift
 *           between the two paths aborts the search instead of being silent.
 */
enum class DfsHandoff { Off, On, Verify };

static DfsHandoff dfs_handoff_mode()
{
  static const DfsHandoff mode = [] {
    const char *value = std::getenv("DETSIM_DFS_HANDOFF");
    if (!value || !*value) return DfsHandoff::On;
    if (!std::strcmp(value, "0") || !std::strcmp(value, "off")) return DfsHandoff::Off;
    if (!std::strcmp(value, "1") || !std::strcmp(value, "on")) return DfsHandoff::On;
    if (!std::strcmp(value, "verify")) return DfsHandoff::Verify;
    throw std::runtime_error("DETSIM_DFS_HANDOFF must be off, on or verify");
  }();
  return mode;
}

/* Two product states are the same state iff they agree on everything the
 * identity encodes: the archived monitor blob, the node status, the property
 * flag and the per-node captured content hashes. Reopening a state and taking
 * the just-captured one must always satisfy this. */
static void require_same_product_state(const sys_state& reopened,
                                       const sys_state& captured)
{
  bool equal = reopened.property_failed == captured.property_failed &&
               reopened.faults_used == captured.faults_used &&
               reopened.crashes_used == captured.crashes_used &&
               reopened.abstract_hash == captured.abstract_hash &&
               reopened.has_abstract_hash == captured.has_abstract_hash &&
               reopened.model_identity == captured.model_identity;
  for (int node = 0; node < NP; ++node)
    equal = equal && reopened.ts_hash[node] == captured.ts_hash[node] &&
            reopened.status[node] == captured.status[node] &&
            reopened.user_state[node] == captured.user_state[node];
  if (!equal || reopened.identity_hash() != captured.identity_hash())
    throw std::runtime_error(
        "DFS state handoff disagrees with reopening the saved state");
}

struct DFSFrame
{
  hash_type ss_hash=0;
  int depth=0;
  int state=0;
  std::optional<sys_state> s;
  /* One resumable enumerator per frame: DFS must be able to dive into a
   * successor and come back for the next choice, so it drives next() itself
   * instead of letting a callback own the loop. */
  std::optional<detsim::search::Expansion> expansion;
  SearchCoverage coverage;
};

int do_dfs_iterative(hash_type initial_ss_hash, int initial_depth,
                     std::optional<SearchExitedReceipt>& exited_receipt,
                     bool& depth_limit_reached,
                     uint64_t* out_ample_pruned = nullptr)
{
  std::vector<DFSFrame> stack;
  stack.reserve(1024);
  std::unordered_map<hash_type, size_t> on_stack_count;
  uint64_t ample_pruned_states = 0;

  DFSFrame root;
  root.ss_hash = initial_ss_hash;
  root.depth = initial_depth;
  root.state = 0;
  on_stack_count[root.ss_hash]++;
  stack.push_back(std::move(root));

  auto stop_for_violation = [&]() {
    stop_status_monitor();
    detsim::ui::ui_printf("Stopped for illegal state. Searched for %zu "
                          "sys_states (new: %zu)\n",
                          states_searched_this_run, states_new_this_run);
    show_syscall_history();
    double time_used = gettime() - start_time;
    detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                          time_used, states_searched_this_run / time_used);
    StateStore::instance().print_stats();
    detsim::search::audit::summary("dfs", initial_depth, initial_ss_hash,
                                  states_searched_this_run, state_set.size(),
                                  "Violation", state_set);
    return 1;
  };

  auto finish_frame = [&](const SearchCoverage& coverage, bool publish) {
    const SearchCoverage result = coverage;
    const hash_type finished_hash = stack.back().ss_hash;
    const bool frame_ample_pruned =
        stack.back().expansion && stack.back().expansion->ample_pruned();
    if (frame_ample_pruned)
      ++ample_pruned_states;
    if (publish && !frame_ample_pruned)
    {
      dfs_coverage[finished_hash][stack.back().depth] = result;
      // Inductively all actors/choices and every child's reachable closure
      // finished without a cutoff. This proof is independent of query depth.
      if (!result.depth_cut)
        fully_covered.insert(finished_hash);
    }
    auto it = on_stack_count.find(finished_hash);
    if (it != on_stack_count.end())
    {
      if (--it->second == 0)
        on_stack_count.erase(it);
    }
    stack.pop_back();
    if (!stack.empty()) stack.back().coverage.merge(result);
    depth_limit_reached |= result.depth_cut;
  };

  while (!stack.empty())
  {
    if (sigint_received)
    {
      stop_status_monitor();
      detsim::ui::ui_printf("Program received signal SIGINT, Interrupt.\n");
      detsim::ui::ui_printf("Flushing pending state writes...\n");
      StateStore::instance().wait_for_completion();
      StateStorePacked::instance().flush_index();
      SysStateStore::instance().flush_index();
      detsim::ui::ui_printf(
          "Searched for %zu sys_states (new: %zu), total unique: %zu\n",
          states_searched_this_run, states_new_this_run, state_set.size());
      if (ptmc_state.running_state.ss_hash == 0)
        LOG_CRIT(
            "Current state hash is 0. This should not happen if states are "
            "properly saved.");
      show_syscall_history();
      stop_status_monitor();
      double time_used = gettime() - start_time;
      detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                            time_used, states_searched_this_run / time_used);
      StateStore::instance().print_stats();
      sigint_received = 0;
      return 1;
    }

    DFSFrame &frame = stack.back();

    if (frame.state == 0)
    {
      states_searched_this_run++;
      detsim::search::audit::coverage(detsim::search::audit::kCoverageEntry);
      bool is_new = !state_set.count(frame.ss_hash);
      if (is_new)
      {
        state_set.emplace(frame.ss_hash);
        states_new_this_run++;
      }

      if (fully_covered.count(frame.ss_hash))
      {
        detsim::search::audit::coverage(detsim::search::audit::kCoverageSkipFully);
        finish_frame({}, false);
        continue;
      }
      const auto cached = dfs_coverage.find(frame.ss_hash);
      if (cached != dfs_coverage.end())
      {
        const auto outcome = cached->second.find(frame.depth);
        if (outcome != cached->second.end())
        {
          detsim::search::audit::coverage(detsim::search::audit::kCoverageSkipDepth);
          finish_frame(outcome->second, false);
          continue;
        }
      }

      /* A parent hands its freshly captured successor over directly; only a
       * frame that was not produced by an ancestor expansion (the root, or one
       * resumed after a memo/backtrack) has to reopen the saved state. */
      if (!frame.s)
        frame.s.emplace(frame.ss_hash);
      if (frame.s->property_failed)
        return stop_for_violation();
      detsim::search::ExpandOptions expand_opts;
      expand_opts.is_cycle_target = [&](hash_type h) {
        return on_stack_count.count(h) > 0;
      };
      frame.expansion.emplace(*frame.s, true, expand_opts);
      if (!frame.expansion->expanded())
      {
        // A terminal state expands the empty set; the cutoff is a completed
        // result for this configuration, not a partial enumeration.
        finish_frame({}, true);
        continue;
      }
      if (frame.depth <= 0)
      {
        finish_frame({true}, true);
        continue;
      }
      detsim::search::audit::coverage(detsim::search::audit::kCoverageExpand);
      if (!is_new)
        detsim::search::audit::coverage(detsim::search::audit::kCoverageReexpand);
      frame.state = 2;
    }

    if (frame.state == 2)
    {
      /* Defensive: a frame always owns its state now, but reopening keeps the
       * resume path correct if that ever changes. */
      if (!frame.s)
      {
        frame.s.emplace(frame.ss_hash);
        frame.expansion->rebind(*frame.s);
      }
      for (int j = 0; j < NP; j++)
      {
        ptmc_state.status[j] = frame.s->status[j];
      }

      TransitionResult result;
      int choice = -1;
      int cardinality = 0;
      if (!frame.expansion->next(result, choice, cardinality))
      {
        // Every actor/choice of this configuration and all their bounded child
        // queries finished.
        finish_frame(frame.coverage, true);
        continue;
      }
      poll_status_monitor();
      g_save_time_us += result.save_time.count();
      g_restore_time_us += result.restore_time.count();
      g_restore_count++;
      g_save_count++;
      g_states_searched = states_searched_this_run;
      g_states_new = states_new_this_run;
      g_queue_size = 0;

      if (result.property_violation != 0)
        return stop_for_violation();

      const ActorAction& actor = frame.expansion->current_actor();
      remember_search_exited(exited_receipt, frame.ss_hash, actor, result);
      LOG_DEBUG("DFS depth %d, tracee %d, choose %d, hash %016lx",
                frame.depth, actor.process, ptmc_state.choose,
                result.new_state.ss_hash);

      DFSFrame new_frame;
      new_frame.ss_hash = result.new_state.ss_hash;
      new_frame.depth = frame.depth - 1;
      new_frame.state = 0;
      /* The successor was just captured; reopening it from SysStateStore
       * would pay a full metadata decode plus one tracee decode per node for
       * a state this frame already owns byte for byte. Reopening also drops
       * the transient host thread bindings, so clear the captured ones: the
       * restore path must resolve bindings from ts_hash exactly as it does
       * for a reopened state. */
      const DfsHandoff handoff = dfs_handoff_mode();
      if (handoff != DfsHandoff::Off)
      {
        result.new_state.clear_runtime_bindings();
        if (handoff == DfsHandoff::Verify)
        {
          const sys_state reopened(result.new_state.ss_hash);
          require_same_product_state(reopened, result.new_state);
        }
        new_frame.s = std::move(result.new_state);
      }
      /* The parent keeps its state: reopening it on every backtrack costs a
       * full metadata decode plus one tracee decode per node, and a depth-first
       * stack holds at most `depth` frames (a few hundred KB). The enumerator
       * also points at it, so keeping it alive is what makes resume free. */
      on_stack_count[new_frame.ss_hash]++;
      stack.push_back(std::move(new_frame));
      continue;
    }
  }

  if (out_ample_pruned)
    *out_ample_pruned = ample_pruned_states;
  return 0;
}

int exec_dfs(int depth)
{
  reset_model_budget();
  reset_search_session_if_isolated();
  detsim::resident::Scope controlled_execution;
  g_save_count = 0; g_save_time_us = 0; g_restore_time_us = 0;
  reset_page_capture_stats();
  detsim::page_restore::reset();
  if (auto* experiment = detsim::experiment::configured_capture())
    experiment->reset_stats();
  srand(time(NULL));
  ptmc_state.mode = PTMC_STATE::MODE_DFS;
  StateStore::instance().reset_stats();
  StateStore::instance().disable_prefetch();
  g_states_searched = 0;
  g_states_new = 0;
  states_searched_this_run = 0;
  states_new_this_run = 0;
  StatusMonitorScope status_monitor;

  StateStore::instance().queue_clear();
  start_time = gettime();

  std::optional<SearchExitedReceipt> exited_receipt;
  bool depth_limit_reached = false;
  uint64_t ample_pruned_states = 0;
  const hash_type root_hash = ptmc_state.running_state.ss_hash;
  const int stopped = do_dfs_iterative(root_hash, depth, exited_receipt,
                                       depth_limit_reached,
                                       &ample_pruned_states);
  if (stopped) {
    stop_status_monitor();
    return stopped;
  }

  stop_status_monitor();
  if (depth_limit_reached)
    detsim::ui::ui_printf(
        "Depth limit reached; Searched for %zu sys_states (new: %zu), total unique: %zu\n",
        states_searched_this_run, states_new_this_run, state_set.size());
  else
    detsim::ui::ui_printf(
        "Complete explore all %zu sys_states (new: %zu), total unique: %zu\n",
        states_searched_this_run, states_new_this_run, state_set.size());
  show_syscall_history();
  double time_used = gettime() - start_time;
  detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n", time_used,
                        states_searched_this_run / time_used);
  StateStore::instance().print_stats();

  uint64_t total_save_us = g_save_time_us.load();
  uint64_t total_restore_us = g_restore_time_us.load();
  detsim::ui::ui_printf("\nTransition Timing:\n");
  detsim::ui::ui_printf("  Total save time:    %lu ms (%.1f%%)\n",
                        total_save_us / 1000,
                        100.0 * total_save_us / (time_used * 1000000));
  detsim::ui::ui_printf("  Total restore time: %lu ms (%.1f%%)\n",
                        total_restore_us / 1000,
                        100.0 * total_restore_us / (time_used * 1000000));
  detsim::ui::ui_printf("  Save+Restore overhead: %.1f%%\n",
                        100.0 * (total_save_us + total_restore_us) /
                            (time_used * 1000000));

  if (auto* experiment = detsim::experiment::configured_capture())
    experiment->report();
  if (page_capture_enabled()) report_page_capture_stats();
  detsim::page_restore::report();
  detsim::ui::ui_printf("SEARCH_WORK {\"transitions\":%zu}\n", g_save_count.load());
  if (ample_pruned_states > 0 ||
      detsim::search::search_config().por == detsim::search::PorMode::Ample)
    detsim::ui::ui_printf("SEARCH_POR {\"ample_pruned\":%llu}\n",
                          static_cast<unsigned long long>(ample_pruned_states));
  detsim::profile::report("TRANSITION_PROFILE");
  report_search_exited(exited_receipt);
  detsim::search::audit::summary(
      "dfs", depth, root_hash, states_searched_this_run, state_set.size(),
      depth_limit_reached ? "Bounded" : "Complete", state_set);

  return 0;
}

int exec_rand(int depth)
{
  ptmc_state.mode = PTMC_STATE::MODE_RAND;
  reset_model_budget();
  reset_search_session_if_isolated();
  start_time = gettime();
  srand(time(NULL));
  hash_type current_hash = ptmc_state.running_state.ss_hash;
  const hash_type root_hash = current_hash;

  /* Statistics for this execution only */
  size_t states_searched_this_run = 0;
  size_t states_new_this_run = 0;

  /* Reset StateStore statistics for this run */
  StateStore::instance().reset_stats();
  StateStore::instance().disable_prefetch();

  /* Initialize global statistics */
  g_queue_size = 0;
  g_traces_searched = 0;
  g_states_searched = states_searched_this_run;
  g_states_new = states_new_this_run;

  StatusMonitorScope status_monitor;

  while (true)
  {
    sys_state s(current_hash);

    for (int k = 0; k < depth; k++)
    {
      // Pick a runnable saved actor; a waiting actor with a finite deadline uses
      // its timeout outcome and is a runnable actor too. The shared enumerator
      // owns that choice (random_actor mode), so the walk uses the same funnel
      // as every other path.
      for (int j = 0; j < NP; j++)
      {
        ptmc_state.status[j] = s.status[j];
        if (s.ts_hash[j] == 0)
        {
          LOG_CRIT("Child state hash is 0 for tracee %d. This should not "
                   "happen if the state is properly saved.",
                   j);
          print_call_stack();
        }
      }

      detsim::search::ExpandOptions walk;
      walk.random_actor = true;
      walk.first_choice_preset = -1;
      TransitionResult result;
      int choice = -1;
      int cardinality = 0;
      bool produced = false;
      try
      {
        detsim::search::Expansion expansion(s, true, walk);
        produced = expansion.next(result, choice, cardinality);
      }
      catch (const std::exception&)
      {
        /* A random walk samples; it never claims completeness. A configuration
         * the enumerator rejects ends this walk, as it did before the paths
         * were unified, instead of taking the tracer down with it. */
        break;
      }
      if (!produced)
        break;
      poll_status_monitor();
      g_save_count++;
      g_save_time_us += result.save_time.count();
      g_restore_time_us += result.restore_time.count();

      bool is_new = !state_set.count(result.new_state.ss_hash);
      if (is_new)
      {
        state_set.emplace(result.new_state.ss_hash);
        states_new_this_run++;
      }
      states_searched_this_run++;

      if (result.property_violation != 0)
      {
        stop_status_monitor();
        detsim::ui::ui_printf("Stopped for illegal state. Searched for %zu "
                              "sys_states (new: %zu)\n",
                              states_searched_this_run, states_new_this_run);
        show_syscall_history();
        double time_used = gettime() - start_time;
        detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                              time_used, states_searched_this_run / time_used);
        StateStore::instance().print_stats();
        detsim::search::audit::summary("rand", depth, root_hash,
                                       states_searched_this_run, state_set.size(),
                                       "Violation", state_set);
        return 1;
      }
      g_states_searched = states_searched_this_run;
      g_states_new = states_new_this_run;

      s = std::move(result.new_state);
    }

    if (sigint_received)
    {
      stop_status_monitor();
      detsim::ui::ui_printf("Program received signal SIGINT, Interrupt.\n");
      /* Wait for pending StateStore writes to complete to ensure data
       * consistency */
      detsim::ui::ui_printf("Flushing pending state writes...\n");
      StateStore::instance().wait_for_completion();
      /* Flush StateStorePacked index */
      StateStorePacked::instance().flush_index();
      /* Flush SysStateStore index to merge incremental entries */
      SysStateStore::instance().flush_index();
      detsim::ui::ui_printf(
          "Searched for %zu sys_states (new: %zu), total unique: %zu\n",
          states_searched_this_run, states_new_this_run, state_set.size());
      if (ptmc_state.running_state.ss_hash == 0)
        LOG_CRIT("Current state hash is 0. This should not happen if states "
                 "are properly saved.");
      show_syscall_history();
      stop_status_monitor();
      double time_used = gettime() - start_time;
      detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n",
                            time_used, states_searched_this_run / time_used);
      StateStore::instance().print_stats();

      uint64_t total_save_us = g_save_time_us.load();
      uint64_t total_restore_us = g_restore_time_us.load();
      detsim::ui::ui_printf("\nTransition Timing:\n");
      detsim::ui::ui_printf("  Total save time:    %lu ms (%.1f%%)\n",
                            total_save_us / 1000,
                            100.0 * total_save_us / (time_used * 1000000));
      detsim::ui::ui_printf("  Total restore time: %lu ms (%.1f%%)\n",
                            total_restore_us / 1000,
                            100.0 * total_restore_us / (time_used * 1000000));
      detsim::ui::ui_printf("  Save+Restore overhead: %.1f%%\n",
                            100.0 * (total_save_us + total_restore_us) /
                                (time_used * 1000000));

      /* A random walk ends here: the receipt is emitted on the same exit path
       * that reports the counts, so an interrupted sampling run still leaves a
       * machine-readable record (status "Random", never a coverage claim). */
      detsim::search::audit::summary("rand", depth, root_hash,
                                     states_searched_this_run, state_set.size(),
                                     "Random", state_set);
      sigint_received = 0;
      state_set.clear();
      return 0;
    }
    g_traces_searched++;
  }
  stop_status_monitor();
  detsim::ui::ui_printf(
      "Complete explore all %zu sys_states (new: %zu), total unique: %zu\n",
      states_searched_this_run, states_new_this_run, state_set.size());
  show_syscall_history();
  double time_used = gettime() - start_time;
  detsim::ui::ui_printf("Time elapsed: %lfs, speed = %lf states/s\n", time_used,
                        states_searched_this_run / time_used);
  StateStore::instance().print_stats();

  uint64_t total_save_us = g_save_time_us.load();
  uint64_t total_restore_us = g_restore_time_us.load();
  detsim::ui::ui_printf("\nTransition Timing:\n");
  detsim::ui::ui_printf("  Total save time:    %lu ms (%.1f%%)\n",
                        total_save_us / 1000,
                        100.0 * total_save_us / (time_used * 1000000));
  detsim::ui::ui_printf("  Total restore time: %lu ms (%.1f%%)\n",
                        total_restore_us / 1000,
                        100.0 * total_restore_us / (time_used * 1000000));
  detsim::ui::ui_printf("  Save+Restore overhead: %.1f%%\n",
                        100.0 * (total_save_us + total_restore_us) /
                            (time_used * 1000000));
  /* A random walk proves nothing about coverage: the receipt says so. */
  detsim::search::audit::summary("rand", depth, root_hash, states_searched_this_run,
                                state_set.size(), "Random", state_set);

  return 0;
}

namespace {

uint64_t state_abstract_hash(const sys_state& s)
{
  return s.has_abstract_hash ? s.abstract_hash
                             : detsim::user_plugin::compute_abstract_state(s);
}

void flush_search_stores()
{
  StateStore::instance().wait_for_completion();
  StateStorePacked::instance().flush_index();
  SysStateStore::instance().flush_index();
}

struct GuidedEntry
{
  uint64_t hits;
  int depth;
  uint64_t seq;
  hash_type ss_hash;
  uint64_t abs_hash;
};

struct GuidedCmp
{
  bool operator()(const GuidedEntry& a, const GuidedEntry& b) const
  {
    if (a.hits != b.hits) return a.hits > b.hits;
    if (a.depth != b.depth) return a.depth > b.depth;
    return a.seq > b.seq;
  }
};

struct WaypointCandidate
{
  hash_type ss_hash = 0;
  uint64_t abs_hash = 0;
  int depth = 0;
  uint32_t faults_used = 0;
};

struct PctRunStats
{
  uint64_t steps = 0;
  bool violation = false;
  bool interrupted = false;
};

PctRunStats run_pct_walks(const sys_state& root_state, int depth, int bug_depth,
                          int runs, uint64_t seed,
                          std::unordered_map<uint64_t, uint64_t>& abs_hits,
                          std::set<std::pair<uint64_t, uint32_t>>& abs_fault_seen,
                          std::unordered_map<uint64_t, int>& abs_max_depth,
                          std::vector<WaypointCandidate>* waypoints)
{
  PctRunStats stats;
  const int prev_auto = auto_mode;
  const auto prev_mode = ptmc_state.mode;
  auto_mode = 1;
  ptmc_state.mode = PTMC_STATE::MODE_BFS;
  struct RestoreMode {
    int prev_auto;
    decltype(ptmc_state.mode) prev_mode;
    ~RestoreMode() { auto_mode = prev_auto; ptmc_state.mode = prev_mode; }
  } restore{prev_auto, prev_mode};

  for (int r = 0; r < runs; ++r)
  {
    if (sigint_received)
    {
      stats.interrupted = true;
      break;
    }

    std::mt19937_64 rng(seed + static_cast<uint64_t>(r));
    std::set<int> change_points;
    if (depth > 1 && bug_depth > 1)
    {
      const int target_cp = std::min(depth - 1, bug_depth - 1);
      std::uniform_int_distribution<int> dist(1, depth - 1);
      while (static_cast<int>(change_points.size()) < target_cp)
        change_points.insert(dist(rng));
    }

    using ActorKey = std::tuple<int, int, int>;
    std::map<ActorKey, uint64_t> prio;
    uint64_t next_low_prio = (1ULL << 40);
    std::uniform_int_distribution<uint64_t> prio_dist(1ULL << 41, UINT64_MAX);
    auto get_prio = [&](const ActorAction& a) -> uint64_t {
      const ActorKey key{a.process, a.thread, static_cast<int>(a.action)};
      auto it = prio.find(key);
      if (it == prio.end())
        it = prio.emplace(key, prio_dist(rng)).first;
      return it->second;
    };

    sys_state cur = root_state;
    for (int step = 0; step < depth; ++step)
    {
      if (sigint_received)
      {
        stats.interrupted = true;
        break;
      }
      auto actors = enumerated_actor_actions(cur);
      if (actors.empty())
        break;

      ActorAction best = actors[0];
      uint64_t best_prio = get_prio(best);
      for (size_t i = 1; i < actors.size(); ++i)
      {
        const uint64_t p = get_prio(actors[i]);
        const ActorKey ki{actors[i].process, actors[i].thread,
                          static_cast<int>(actors[i].action)};
        const ActorKey kb{best.process, best.thread,
                          static_cast<int>(best.action)};
        if (p > best_prio || (p == best_prio && ki < kb))
        {
          best = actors[i];
          best_prio = p;
        }
      }

      if (change_points.count(step))
      {
        const ActorKey key{best.process, best.thread,
                           static_cast<int>(best.action)};
        prio[key] = next_low_prio--;
      }

      std::vector<int> remaining;
      int cardinality = -1;
      TransitionResult result =
          detsim::search::expand_actor_choice(cur, best, 0, cardinality,
                                              remaining);
      if (!result.property_violation && cardinality > 1)
      {
        const int chosen =
            static_cast<int>(rng() % static_cast<uint64_t>(cardinality));
        if (chosen != 0)
        {
          result = detsim::search::expand_actor_choice(cur, best, chosen,
                                                       cardinality, remaining);
        }
      }

      ++stats.steps;
      ++g_save_count;
      g_save_time_us += result.save_time.count();
      g_restore_time_us += result.restore_time.count();

      const hash_type succ_hash = result.new_state.ss_hash;
      const uint64_t succ_abs = state_abstract_hash(result.new_state);
      state_set.insert(succ_hash);
      const bool new_abs = (abs_hits.find(succ_abs) == abs_hits.end());
      abs_hits[succ_abs]++;
      const bool new_abs_fault =
          abs_fault_seen.emplace(succ_abs, result.new_state.faults_used).second;
      auto md_it = abs_max_depth.find(succ_abs);
      const bool deeper =
          (md_it == abs_max_depth.end() || step + 1 > md_it->second);
      if (deeper)
        abs_max_depth[succ_abs] = step + 1;

      if (waypoints && (new_abs || new_abs_fault || deeper) &&
          result.code != CKPT_DISCARD)
      {
        waypoints->push_back(
            {succ_hash, succ_abs, step + 1, result.new_state.faults_used});
      }

      if (result.property_violation)
      {
        stats.violation = true;
        return stats;
      }

      result.new_state.clear_runtime_bindings();
      cur = std::move(result.new_state);
    }
    if (stats.interrupted)
      break;
  }
  return stats;
}

} // namespace

int exec_guided(int max_depth, size_t max_states)
{
  reset_model_budget();
  reset_search_session_if_isolated();
  detsim::resident::Scope controlled_execution;
  g_save_count = 0; g_save_time_us = 0; g_restore_time_us = 0;
  reset_page_capture_stats();
  detsim::page_restore::reset();
  auto_mode = 1;
  ptmc_state.mode = PTMC_STATE::MODE_BFS;
  StateStore::instance().reset_stats();
  StateStore::instance().disable_prefetch();
  StatusMonitorScope status_monitor;

  start_time = gettime();
  const hash_type root_hash = ptmc_state.running_state.ss_hash;
  sys_state root_state(root_hash);
  const uint64_t root_abs = state_abstract_hash(root_state);

  std::unordered_map<uint64_t, uint64_t> abs_hits;
  std::unordered_set<uint64_t> unique_abs;
  std::priority_queue<GuidedEntry, std::vector<GuidedEntry>, GuidedCmp> pq;
  uint64_t next_seq = 0;
  uint64_t steps = 0;
  uint64_t ample_pruned_states = 0;
  bool bounded = false;
  bool violation = false;
  bool interrupted = false;

  state_set.insert(root_hash);
  unique_abs.insert(root_abs);
  pq.push({0, 0, next_seq++, root_hash, root_abs});

  if (root_state.property_failed)
  {
    violation = true;
  }

  while (!violation && !pq.empty())
  {
    if (sigint_received)
    {
      interrupted = true;
      break;
    }

    GuidedEntry entry = pq.top();
    pq.pop();

    if (expanded_budget(entry.ss_hash) == kExpandedUnbounded)
      continue;

    const uint64_t cur_hits = abs_hits[entry.abs_hash];
    if (entry.hits < cur_hits)
    {
      entry.hits = cur_hits;
      pq.push(entry);
      continue;
    }

    abs_hits[entry.abs_hash]++;
    if (entry.depth >= max_depth)
    {
      bounded = true;
      continue;
    }

    sys_state s(entry.ss_hash);
    for (int j = 0; j < NP; ++j)
      ptmc_state.status[j] = s.status[j];

    detsim::search::ExpandOptions expand_opts;
    expand_opts.is_cycle_target = [&](hash_type h) {
      return state_set.count(h) > 0;
    };
    detsim::search::Expansion expansion(s, true, expand_opts);
    if (expansion.expanded())
    {
      TransitionResult result;
      int choice = -1, cardinality = 0;
      while (expansion.next(result, choice, cardinality))
      {
        poll_status_monitor();
        g_save_time_us += result.save_time.count();
        g_restore_time_us += result.restore_time.count();
        g_save_count++;
        steps++;

        const uint64_t succ_abs = state_abstract_hash(result.new_state);
        unique_abs.insert(succ_abs);

        if (result.property_violation)
        {
          violation = true;
          break;
        }

        if (result.code != CKPT_DISCARD)
        {
          const hash_type successor = result.new_state.ss_hash;
          if (state_set.insert(successor).second)
          {
            pq.push({abs_hits[succ_abs], entry.depth + 1, next_seq++,
                     successor, succ_abs});
            if (max_states > 0 && state_set.size() >= max_states)
            {
              bounded = true;
              break;
            }
          }
        }
      }
      if (expansion.ample_pruned())
        ++ample_pruned_states;
    }

    if (bounded)
      break;
    if (!violation)
      record_expanded(entry.ss_hash, kExpandedUnbounded);
  }

  stop_status_monitor();
  if (interrupted)
  {
    flush_search_stores();
    sigint_received = 0;
  }
  const char* status = violation ? "violation"
                       : interrupted ? "interrupted"
                       : (bounded || !pq.empty()) ? "bounded"
                       : "complete";
  if (violation)
    show_syscall_history();
  nlohmann::json summary = {
      {"status", status},
      {"steps", steps},
      {"unique_states", state_set.size()},
      {"unique_abstract", unique_abs.size()},
      {"max_depth", max_depth},
      {"max_states", max_states},
      {"violation", violation}};
  detsim::ui::ui_printf("GUIDED_RESULT %s\n", summary.dump().c_str());
  detsim::ui::ui_printf("SEARCH_WORK {\"transitions\":%zu}\n", g_save_count.load());
  if (ample_pruned_states > 0 ||
      detsim::search::search_config().por == detsim::search::PorMode::Ample)
    detsim::ui::ui_printf("SEARCH_POR {\"ample_pruned\":%llu}\n",
                          static_cast<unsigned long long>(ample_pruned_states));
  detsim::search::audit::summary(
      "guided", max_depth, root_hash, steps, state_set.size(),
      violation ? "Violation" : (bounded ? "Bounded" : "Complete"), state_set);
  return violation ? 1 : 0;
}

int exec_pct(int depth, int bug_depth, int runs, uint64_t seed)
{
  if (depth < 1 || bug_depth < 1 || runs < 1)
  {
    detsim::ui::ui_printf("Invalid PCT parameters: depth, bug_depth, runs must be >= 1\n");
    return 1;
  }
  reset_model_budget();
  reset_search_session_if_isolated();
  detsim::resident::Scope controlled_execution;
  g_save_count = 0; g_save_time_us = 0; g_restore_time_us = 0;
  StateStore::instance().reset_stats();
  StateStore::instance().disable_prefetch();
  StatusMonitorScope status_monitor;

  start_time = gettime();
  const hash_type root_hash = ptmc_state.running_state.ss_hash;
  sys_state root_state(root_hash);

  std::unordered_map<uint64_t, uint64_t> abs_hits;
  std::set<std::pair<uint64_t, uint32_t>> abs_fault_seen;
  std::unordered_map<uint64_t, int> abs_max_depth;

  state_set.insert(root_hash);
  const uint64_t root_abs = state_abstract_hash(root_state);
  abs_hits[root_abs] = 1;
  abs_fault_seen.emplace(root_abs, root_state.faults_used);
  abs_max_depth[root_abs] = 0;

  PctRunStats stats =
      run_pct_walks(root_state, depth, bug_depth, runs, seed, abs_hits,
                    abs_fault_seen, abs_max_depth, nullptr);

  stop_status_monitor();
  if (stats.interrupted)
  {
    flush_search_stores();
    sigint_received = 0;
  }
  if (stats.violation)
    show_syscall_history();

  nlohmann::json summary = {
      {"runs", runs},
      {"steps", stats.steps},
      {"unique_states", state_set.size()},
      {"unique_abstract", abs_hits.size()},
      {"depth", depth},
      {"bug_depth", bug_depth},
      {"seed", seed},
      {"violation", stats.violation},
      {"interrupted", stats.interrupted}};
  detsim::ui::ui_printf("PCT_RESULT %s\n", summary.dump().c_str());
  detsim::search::audit::summary(
      "pct", depth, root_hash, stats.steps, state_set.size(),
      stats.violation ? "Violation" : "Random", state_set);
  return stats.violation ? 1 : 0;
}

int exec_hybrid(int walk_depth, int bug_depth, int walks, int bfs_depth,
                size_t max_waypoints, uint64_t seed)
{
  if (walk_depth < 1 || bug_depth < 1 || walks < 1 || bfs_depth < 0)
  {
    detsim::ui::ui_printf("Invalid hybrid parameters\n");
    return 1;
  }
  reset_model_budget();
  reset_search_session_if_isolated();
  detsim::resident::Scope controlled_execution;
  g_save_count = 0; g_save_time_us = 0; g_restore_time_us = 0;
  StateStore::instance().reset_stats();
  StateStore::instance().disable_prefetch();
  StatusMonitorScope status_monitor;

  start_time = gettime();
  const hash_type root_hash = ptmc_state.running_state.ss_hash;
  sys_state root_state(root_hash);

  std::unordered_map<uint64_t, uint64_t> abs_hits;
  std::set<std::pair<uint64_t, uint32_t>> abs_fault_seen;
  std::unordered_map<uint64_t, int> abs_max_depth;
  std::vector<WaypointCandidate> candidates;

  state_set.insert(root_hash);
  const uint64_t root_abs = state_abstract_hash(root_state);
  abs_hits[root_abs] = 1;
  abs_fault_seen.emplace(root_abs, root_state.faults_used);
  abs_max_depth[root_abs] = 0;
  candidates.push_back({root_hash, root_abs, 0, root_state.faults_used});

  // Stage A: PCT walks to discover diverse/rare waypoints.
  PctRunStats stage_a =
      run_pct_walks(root_state, walk_depth, bug_depth, walks, seed, abs_hits,
                    abs_fault_seen, abs_max_depth, &candidates);

  uint64_t stage_b_steps = 0;
  size_t selected_count = 0;
  bool violation = stage_a.violation;
  bool interrupted = stage_a.interrupted;

  // Deduplicate and rank candidate waypoints by rarity, depth, and faults_used.
  std::unordered_map<hash_type, WaypointCandidate> best_by_hash;
  for (const auto& wp : candidates)
  {
    auto it = best_by_hash.find(wp.ss_hash);
    if (it == best_by_hash.end() || wp.depth > it->second.depth)
      best_by_hash[wp.ss_hash] = wp;
  }
  std::vector<WaypointCandidate> ranked;
  ranked.reserve(best_by_hash.size());
  for (const auto& [h, wp] : best_by_hash)
  {
    (void)h;
    ranked.push_back(wp);
  }
  std::sort(ranked.begin(), ranked.end(),
            [&](const WaypointCandidate& a, const WaypointCandidate& b) {
              const uint64_t ha = abs_hits[a.abs_hash];
              const uint64_t hb = abs_hits[b.abs_hash];
              if (ha != hb) return ha < hb;
              if (a.depth != b.depth) return a.depth > b.depth;
              if (a.faults_used != b.faults_used)
                return a.faults_used > b.faults_used;
              return a.ss_hash < b.ss_hash;
            });
  if (max_waypoints > 0 && ranked.size() > max_waypoints)
    ranked.resize(max_waypoints);
  selected_count = ranked.size();

  // Stage B: Bounded BFS from each selected waypoint.
  if (!violation && !interrupted && bfs_depth > 0)
  {
    const int prev_auto = auto_mode;
    const auto prev_mode = ptmc_state.mode;
    auto_mode = 1;
    ptmc_state.mode = PTMC_STATE::MODE_BFS;
    struct RestoreMode {
      int prev_auto;
      decltype(ptmc_state.mode) prev_mode;
      ~RestoreMode() { auto_mode = prev_auto; ptmc_state.mode = prev_mode; }
    } restore{prev_auto, prev_mode};

    std::unordered_set<hash_type> expanded_stage_b;
    for (const auto& wp : ranked)
    {
      if (violation || interrupted)
        break;
      if (expanded_stage_b.count(wp.ss_hash))
        continue;

      std::deque<std::pair<hash_type, int>> q;
      q.emplace_back(wp.ss_hash, 0);
      while (!q.empty() && !violation)
      {
        if (sigint_received)
        {
          interrupted = true;
          break;
        }
        auto [cur_hash, rel_depth] = q.front();
        q.pop_front();
        if (rel_depth >= bfs_depth)
          continue;
        if (!expanded_stage_b.insert(cur_hash).second)
          continue;

        sys_state s(cur_hash);
        for (int j = 0; j < NP; ++j)
          ptmc_state.status[j] = s.status[j];
        if (s.property_failed)
        {
          violation = true;
          break;
        }

        detsim::search::ExpandOptions expand_opts;
        expand_opts.is_cycle_target = [&](hash_type h) {
          return expanded_stage_b.count(h) > 0;
        };
        detsim::search::Expansion expansion(s, true, expand_opts);
        if (!expansion.expanded())
          continue;

        TransitionResult result;
        int choice = -1, cardinality = 0;
        while (expansion.next(result, choice, cardinality))
        {
          poll_status_monitor();
          g_save_time_us += result.save_time.count();
          g_restore_time_us += result.restore_time.count();
          g_save_count++;
          stage_b_steps++;

          const hash_type succ_hash = result.new_state.ss_hash;
          const uint64_t succ_abs = state_abstract_hash(result.new_state);
          state_set.insert(succ_hash);
          abs_hits[succ_abs]++;

          if (result.property_violation)
          {
            violation = true;
            break;
          }
          if (result.code != CKPT_DISCARD && rel_depth + 1 < bfs_depth &&
              !expanded_stage_b.count(succ_hash))
          {
            q.emplace_back(succ_hash, rel_depth + 1);
          }
        }
      }
    }
  }

  stop_status_monitor();
  if (interrupted)
  {
    flush_search_stores();
    sigint_received = 0;
  }
  if (violation)
    show_syscall_history();

  nlohmann::json summary = {
      {"waypoints", selected_count},
      {"stage_a_steps", stage_a.steps},
      {"stage_b_steps", stage_b_steps},
      {"unique_states", state_set.size()},
      {"unique_abstract", abs_hits.size()},
      {"violation", violation},
      {"interrupted", interrupted}};
  detsim::ui::ui_printf("HYBRID_RESULT %s\n", summary.dump().c_str());
  detsim::search::audit::summary(
      "hybrid", walk_depth + bfs_depth, root_hash,
      stage_a.steps + stage_b_steps, state_set.size(),
      violation ? "Violation" : "Random", state_set);
  return violation ? 1 : 0;
}
