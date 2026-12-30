/*
 * state.h - State management
 */

#ifndef __STATE_H
#define __STATE_H

#include "../engine/pending_syscall.h"
#include "../engine/thread_manager.h"  // For MAX_THREADS_PER_PROCESS
#include "../fs/fsstate.h"
#include "../net/sockstate.h"
#include <sys/user.h>
#include <unistd.h>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include "futexstate.h"

/* Explicit manual timeout/crash transitions; ordinary transitions retain -1/choices. */
enum {
  DETSIM_CHOICE_TIMEOUT = -2,
  DETSIM_CHOICE_CRASH_CLEAN = -3,
  DETSIM_CHOICE_CRASH_POWERLOSS = -4,
  DETSIM_CHOICE_NET_ISOLATE = -5,
  DETSIM_CHOICE_NET_HEAL = -6
};

/* The model budget counts approximation actions. Spending beyond the initial
 * budget saturates at zero: it is reported, never enforced, and never causes a
 * transition, a restore or a search to fail. */
inline constexpr int kInitialModelBudget = 5;
void reset_model_budget(void);
void consume_model_budget(int cost);
#include "process/process_state.h"


// Runtime provenance is deliberately separate from persistent state identity.
void clear_snapshot_thread_bindings();
/* Explicit opt-in for copying a saved snapshot into a fresh, same-layout process
 * incarnation (parallel seed workers). Normal restore still requires provenance
 * recorded by capture in the same process. */
void adopt_snapshot_bindings(int index, hash_type hash, const tracee_state& target);
/* Same explicit adoption, but creates parked carriers for a saved multi-thread
 * layout from a fresh single-main process. Requires prepare_thread_pool first. */
void adopt_snapshot_threads(int index, hash_type hash, const tracee_state& target);

/* ======================================================================
 * State Data Format (shared with StateStore)
 * ====================================================================== */

inline constexpr uint32_t FLAT_SNAPSHOT_VERSION = 37;
inline constexpr uint32_t PAGE_SNAPSHOT_VERSION = 38;

/* Packed to avoid alignment padding */
struct __attribute__((packed)) StateDataHeader
{
  uint32_t magic;         // 'DSTM' = 0x4453544D
  uint32_t version;       // 37: flat; 38: pages (stable VFS inode lifecycle)
  uint32_t num_regions;   // number of memory regions
  uint64_t tstate_offset; // offset to serialized tracee_state
  uint64_t tstate_size;   // size of serialized tracee_state
  uint64_t maps_offset;   // offset to mappings data (text format)
  uint64_t maps_size;     // size of mappings data
  uint64_t regs_offset;   // offset to register data
};
static_assert(sizeof(StateDataHeader) == 52, "StateDataHeader size must be 52 bytes");

/* Packed to avoid alignment padding */
struct __attribute__((packed)) RegionInfo
{
  uint64_t start;
  uint64_t end;
  uint64_t offset; // flat: byte offset in blob; pages: first PageRef index
  uint32_t prot;   // protection flags (PROT_READ/WRITE/EXEC)
  char flags[5];   // original flags string from /proc/pid/maps (e.g., "rwxp")
};
static_assert(sizeof(RegionInfo) == 33, "RegionInfo size must be 33 bytes");

/* ======================================================================
 * Syscall Info Structure
 * ====================================================================== */

struct syscall_info
{
  int nr;
  /* only modified parameters will have value */
  uintptr_t rval;
  uintptr_t args[6];

  template <class Archive>
  void serialize(Archive &ar);
};

/* ======================================================================
 * Thread State (Single Thread State for Multi-threading Support)
 * ====================================================================== */

/**
 * @brief Per-thread state for multi-threading support
 *
 * Each thread in a tracee process has a thread_state entry. The tid field
 * is a virtual TID (stable index + 1) that remains constant across state
 * saves/loads. The physical_tid is the actual kernel thread ID which may
 * change when states are restored.
 *
 * alive is semantic lifecycle; physical_tid is a transient runtime binding.
 * Loading an archive never grants permission to control a host task.
 */
struct thread_state
{
  pid_t tid;                      // Virtual TID (stable thread index + 1)
  pid_t physical_tid;             // Runtime only; omitted from archives
  bool alive;                    // Logical lifecycle, independent of binding
  std::array<char,16> comm{};      // Canonical logical task name, frozen on exit
  int exit_code = 0;             // Frozen virtual exit status
  struct user_regs_struct regs{}; // General-purpose register context
  std::vector<uint8_t> xstate;     // Complete Linux NT_X86_XSTATE register set
  uint64_t clone_flags;           // Clone flags used to create this thread
  uint64_t stack_addr;            // Stack address (for clone)
  pid_t ptid;                     // Parent thread TID
  bool is_main;                   // Whether this is the main thread
  std::optional<PendingSyscall> pending_syscall; // Logical unfinished call
  uint64_t robust_list_head = 0;   // Logical native robust-list registration
  uint64_t altstack_sp = 0, altstack_size = 0; // Virtual native alternate stack
  uint32_t altstack_flags = 2;     // SS_DISABLE; SS_AUTODISARM retained
  uint64_t signal_mask = 0;        // Linux native 64-signal blocked mask
  uint64_t clear_child_tid = 0;    // Logical set_tid_address / CLONE_CHILD_CLEARTID
  uint64_t pending_child_settid = 0;
  bool child_settid_pending = false; // Attempt at first child schedule, even for NULL

  thread_state() : tid(0), physical_tid(0), alive(false), clone_flags(0), stack_addr(0), ptid(0), is_main(false)
  {
    // regs will be zero-initialized by the default member initializer
  }

  template <class Archive>
  void serialize(Archive &ar)
  {
    ar(tid, alive, exit_code, regs.r15, regs.r14, regs.r13, regs.r12, regs.rbp, regs.rbx,
       regs.r11, regs.r10, regs.r9, regs.r8, regs.rax, regs.rcx, regs.rdx,
       regs.rsi, regs.rdi, regs.orig_rax, regs.rip, regs.cs, regs.eflags,
       regs.rsp, regs.ss, regs.fs_base, regs.gs_base, regs.ds, regs.es,
       regs.fs, regs.gs, clone_flags, stack_addr, ptid, is_main, xstate,
       clear_child_tid, pending_child_settid, child_settid_pending, signal_mask, robust_list_head,
       altstack_sp, altstack_size, altstack_flags);
    bool terminated=false;
    for(char& byte:comm) {
      ar(byte);
      if(terminated && byte) throw std::runtime_error("Noncanonical logical thread name");
      if(!byte) terminated=true;
    }
    if(!terminated) throw std::runtime_error("Unterminated logical thread name");
    bool pending = pending_syscall.has_value();
    ar(pending);
    if constexpr (Archive::is_loading::value) {
      if (pending) pending_syscall.emplace();
      else pending_syscall.reset();
      physical_tid = 0;
    }
    if (pending) ar(*pending_syscall);
  }
};

/* Thread creation record for tracking clone parameters */
struct thread_create_info
{
  pid_t virtual_tid;     // Virtual TID (stable thread index + 1)
  pid_t physical_tid;    // Physical TID (actual kernel thread ID)
  uint64_t clone_flags;
  uint64_t stack_addr;
  pid_t ptid;

  template <class Archive>
  void serialize(Archive &ar)
  {
    ar(virtual_tid, clone_flags, stack_addr, ptid);
    if constexpr (Archive::is_loading::value) physical_tid = 0;
  }
};

/* ======================================================================
 * Tracee State (Single Process State)
 * ====================================================================== */

/**
 * @brief Per-process state for a single tracee (traced process)
 *
 * tracee_state captures all state associated with a single traced process:
 * - Register context for all threads
 * - Memory mappings and heap state
 * - File system state (VFS)
 * - Socket/network state
 * - Thread management information
 *
 * This structure is serialized/deserialized for state save/load operations.
 * The threads vector maintains stable virtual TIDs even after threads exit.
 */
typedef struct tracee_state
{
  /* Last completed syscall information */
  syscall_info si[MAX_THREADS_PER_PROCESS];  // Per-thread syscall info

  uintptr_t brk;
  struct timeval tv;
  FileSystemState fs_state;
  SockState sock_state;
  ProcessKernelState process_state;

  /* FdManager state - saved to preserve fd allocation state */
  FdManager fd_manager_state;

  /* Multi-threading support */
  std::vector<thread_state> threads;        // All thread states
  std::vector<thread_create_info> thread_create_records;  // Thread creation history
  pid_t main_tid;                           // Main thread TID
  int current_thread_idx;                   // Currently selected thread index

  /* Futex state for thread synchronization */
  std::optional<FutexState> futex_state;   // Branch-owned queues, keyed by virtual TID

  /* ---------------------------------------------------------
   * Thread Management Methods
   * --------------------------------------------------------- */

  // Add a new thread to this tracee's state
  void add_thread(pid_t tid, uint64_t clone_flags, uint64_t stack, pid_t ptid, bool is_main = false);

  // Remove a thread from this tracee's state
  void remove_thread(pid_t tid);

  // Find a thread by TID
  thread_state* find_thread(pid_t tid);
  const thread_state* find_thread(pid_t tid) const;

  // Get the number of threads
  size_t thread_count() const { return threads.size(); }

  // Find thread index by TID
  int find_thread_index(pid_t tid) const;

  /* ---------------------------------------------------------
   * Constructors
   * --------------------------------------------------------- */

  /* From running process */
  tracee_state(int which, const struct syscall_info info[]);  // Per-thread syscall info

  /* From saved state (hash) */
  tracee_state(hash_type hash);

  // Default constructor - value-initialize all members
  tracee_state()
      : si{}, brk(0), tv{0, 0}, fs_state(), sock_state(),
        threads(), thread_create_records(),
        main_tid(0), current_thread_idx(0), futex_state()
  {
  }

  ~tracee_state() = default;

  // Copy control
  tracee_state(const tracee_state &other) = default;
  tracee_state &operator=(const tracee_state &other) = default;

  // Move control - explicitly default
  tracee_state(tracee_state &&other) noexcept = default;
  tracee_state &operator=(tracee_state &&other) noexcept = default;

  // Explicit memory cleanup - call after copying to ptmc_state to free source
  void clear();

  // Reject inconsistent captured descriptor/resource graphs before use.
  void validate_io_state() const;

  /* ---------------------------------------------------------
   * State Capture (running -> struct -> disk)
   * --------------------------------------------------------- */

  /* ---------------------------------------------------------
   * State Recovery (disk -> struct -> running)
   * --------------------------------------------------------- */

  /* Restore memory mappings for brk */
  void restore_memory_mappings(hash_type ts_hash, int pid, std::vector<maps_item> &maps_out) const;

  /* Recover memory and registers */
  void recover_mem_reg_snapshot(std::vector<maps_item> &maps, hash_type ts_hash, int pid) const;

  /* Restore only node `index`'s process image from `hash` without touching other nodes. */
  void recover_single_node(int index, hash_type hash) const;

  /* ---------------------------------------------------------
   * Thread Recovery Helpers
   * --------------------------------------------------------- */
private:
  friend struct sys_state;
  // Only the product operation may reuse a successful all-node stop barrier.
  void prepare_capture(pid_t pid);
  hash_type save_stopped(pid_t pid, hash_type comparison_hash);
  hash_type capture_stopped(pid_t pid, hash_type comparison_hash);
  void bind_threads_for_restore(int index, hash_type hash);
  void recover_stopped(int index, hash_type hash) const;
  // Restore bodies shared by the checked public APIs and recover_stopped().
  // Only recover_stopped() reaches them without a per-process rseq probe: its
  // callers already ran verify_thread_pool() on the affected owned carriers
  // (one node from tracee_state::recover_running_state, every node from the
  // sys_state all-node preflight) and keep all tasks stopped. Until restore
  // completes, no guest code, thread creation/replacement, or rseq registration
  // may run; only the existing fixed restore syscall injection and pending-EXIT
  // syscall suppression are allowed. Parsing, validation, and every other check
  // are identical to the public path; only the duplicate rseq enumeration is
  // omitted. The public low-level APIs below always keep their own
  // require_no_process_rseq() guard.
  void restore_memory_mappings_unchecked(hash_type ts_hash, int pid,
                                         std::vector<maps_item> &maps_out) const;
  void recover_mem_reg_snapshot_unchecked(std::vector<maps_item> &maps,
                                          hash_type ts_hash, int pid) const;
  void restore_resources(int index) const;
  void restore_thread_registers(pid_t main_pid) const;

public:
  /* ---------------------------------------------------------
   * Serialization
   * --------------------------------------------------------- */
  template <class Archive>
  void serialize(Archive &ar);

  void show_syscall() const;

} tracee_state;

/* ======================================================================
 * System State (Global State for All Processes)
 * ====================================================================== */

/**
 * @brief Global system state for all tracees
 *
 * sys_state represents a complete snapshot of the entire system being traced,
 * including all processes and their states. This is the primary unit of
 * state saving/loading during state space exploration.
 *
 * The ss_hash uniquely identifies this global state, while ts_hash[]
 * identifies the individual tracee states that compose it.
 */
typedef struct sys_state
{
  hash_type ss_hash;        // Ordered global semantic metadata identity
  hash_type ts_hash[NP];    // Per-process state hashes
  tracee_state child[NP];   // Per-process detailed state
  int status[NP];           // Per-process status (running/exited/etc)
  int error_bound = kInitialModelBudget;  // Runtime statistic; not identity.
  bool property_failed = false; // Absorbing property-monitor failure state.
  uint32_t faults_used = 0;     // Number of fault branches taken along this path.
  uint32_t crashes_used = 0;    // Number of crash events injected along this path.
  uint32_t partitions_used = 0; // Number of network partition events injected.
  std::array<uint64_t, NP> net_drop_mask{}; // Bit dst in [src] => drop traffic src->dst.
  uint64_t abstract_hash = 0;   // Reserved for Milestone 3 abstraction hashing.
  bool has_abstract_hash = false;
  /* Opaque per-tracee shadow state supplied by the user's UserState plugin.
   * Captured and restored with the checkpoint; part of state identity. */
  std::array<std::vector<uint8_t>, NP> user_state{};
  std::string model_identity; // Plugin/config/environment compatibility identity.

  // Default constructor - value-initialize all members
  sys_state() : ss_hash(0), ts_hash{}, child{}, status{}, error_bound(kInitialModelBudget) {}

  // Copy control
  sys_state(const sys_state &other) = default;
  sys_state &operator=(const sys_state &other) = default;

  // Move control - explicitly default
  sys_state(sys_state &&other) noexcept = default;
  sys_state &operator=(sys_state &&other) noexcept = default;

  /* From running processes - save */
  sys_state(const struct syscall_info info[][MAX_THREADS_PER_PROCESS],
            const sys_state *restored_source = nullptr, bool persist = true);  // Per-thread syscall info

  /* From saved state (hash) */
  sys_state(hash_type hash);

  ~sys_state(){};

  // Explicit memory cleanup - call after copying to ptmc_state to free source
  void clear();


  /* ---------------------------------------------------------
   * Persistence
   * --------------------------------------------------------- */

  int save_metadata() const;
  void commit_metadata();
  hash_type identity_hash() const;

  /* Re-read the UserState plugin shadow into this state. The constructor
   * inherits the predecessor's blob instead of capturing, so the engine calls
   * this once, after the property check ran, to publish the observations the
   * check recorded (for example the leader of each term) before the identity
   * is committed. */
  void capture_user_state();

  /* Drop the transient host thread bindings that reopening a saved state never
   * restores (archives do not carry them). A caller that hands a just-captured
   * state to the search instead of reopening it must clear these first, or the
   * restore path would trust the captured binding and skip register restores
   * that a reopened state performs. */
  void clear_runtime_bindings();

  /* ---------------------------------------------------------
   * Recovery
   * --------------------------------------------------------- */

  void recover_running_state() const;

  /* ---------------------------------------------------------
   * Serialization
   * --------------------------------------------------------- */
  template <class Archive>
  void serialize(Archive &ar);

} sys_state;

/* ======================================================================
 * State Collections
 * ====================================================================== */

/* Runtime observation/search bookkeeping: child -> (parent, process, choice, actor slot). */
typedef std::unordered_map<hash_type, std::tuple<hash_type, int, int, int>> TSS;
extern TSS state_tree;

/* State queue (BFS exploration) */
typedef std::deque<hash_type> LSS;

/* State set (deduplication) */
typedef std::unordered_set<hash_type> SSS;

/* ======================================================================
 * Queue Management
 * ====================================================================== */

void state_queue_append(sys_state &s);
std::optional<sys_state> state_queue_extract();

/* ======================================================================
 * Tree Management
 * ====================================================================== */

void state_tree_add(const sys_state &s, sys_state &t, int which, int choose);

/* ======================================================================
 * History Display
 * ====================================================================== */

extern bool syscall_history_enabled;
void show_syscall_current();
void show_syscall_history();
void show_syscall(int pid, hash_type ts_hash);

/* ======================================================================
 * Memory Operations
 * ====================================================================== */

/* this would malloc a buffer for the memory. free after use */
void *read_mem(int pid, hash_type ts_hash, uint64_t addr, long size);

/* ======================================================================
 * Helper Functions
 * ====================================================================== */

void get_maps_item(std::vector<maps_item> &items, FILE *maps);
bool mapping_exists(maps_item &a, std::vector<maps_item> &array);

/* ======================================================================
 * Statistics
 * ====================================================================== */

namespace detsim {

/* Opt-in capture-layout memoization counters. Layouts contain only text-derived
 * metadata; no kernel state or captured bytes are cached. */
struct CaptureLayoutCacheStats
{
  uint64_t lookups = 0;
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t builds = 0;
  uint64_t admits = 0;
  uint64_t evictions = 0;
  uint64_t oversize = 0;
  uint64_t verify_checks = 0;
  uint64_t verify_mismatches = 0;
  size_t entries = 0;
};

CaptureLayoutCacheStats capture_layout_cache_stats();
void clear_capture_layout_cache();

} // namespace detsim

/* ======================================================================
 * Global Cleanup
 * ====================================================================== */

void cleanup_all();

#endif /* __STATE_H */
