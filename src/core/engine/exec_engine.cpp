/*
 * exec_engine.cpp - Integrated execution engine
 */

#include "exec_engine.h"
#include "thread_manager.h"
#include "thread_pool.h"
#include "pending_syscall.h"
#include "pending_io.h"
#include "signal_handler.h"
#include "syscall/dispatcher.h"
#include "guest.h"
#include "log_wrapper.h"
#include "monitor.h"
#include "state/state.h"
#include "search/search_config.h"
#include "proc_status.h"
#include <linux/audit.h>
#include <chrono>
#include <climits>
#include <cstdio>
#include <stdexcept>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PTRACE_TRAP_SIG (SIGTRAP | 0x80)
#define CKPT_YES 1
#define CKPT_NO 0
#define CKPT_EXIT 2
#define CKPT_STOP 3
#define CKPT_DISCARD 4

ExecutionEngine::ExecutionEngine()
{
}

void ExecutionEngine::init_tracee(int tracee_idx)
{
    // Thread managers are initialized globally
    LOG_DEBUG("ExecutionEngine initialized for tracee %d", tracee_idx);
}

bool ExecutionEngine::handle_signal(pid_t pid, int wstatus)
{
    detsim::resident::invalidate(pid);
    SignalResult result = sig::process(pid, wstatus);

    if (sig::should_stop(result)) {
        LOG_ERROR("Fatal signal received, stopping tracee %d", pid);
        ptmc_state.status[ptmc_state.cursor] = dstatus_crash(result.exit_status);
        return false;
    }

    if (result.action == SignalAction::SPECIAL && result.should_retry) {
        // Retry the syscall (e.g., after dismissing SIGURG)
        ptrace_right(PTRACE_SYSCALL, pid, NULL, NULL);
        waitpid(pid, &wstatus, 0);
        return handle_signal(pid, wstatus);
    }

    return true;
}

// Wait for tracee to reach next syscall entry (or signal). When StepTimeoutMs > 0,
// detects pure user-space infinite loops / spins, stops the tracee with SIGSTOP,
// records dstatus_hung(), and returns false so do_single_syscall() stops cleanly.
static bool wait_for_user_syscall_entry(pid_t pid, int& wstatus)
{
    const int64_t timeout_ms = detsim::search::search_config().step_timeout_ms;
    if (timeout_ms <= 0) {
        waitpid(pid, &wstatus, 0);
        return true;
    }

    // Fast path: most normal user segments reach a syscall within microseconds.
    for (int spin = 0; spin < 64; ++spin) {
        const pid_t r = waitpid(pid, &wstatus, WNOHANG);
        if (r == pid) return true;
        if (r < 0 && errno != EINTR) {
            waitpid(pid, &wstatus, 0);
            return true;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const pid_t r = waitpid(pid, &wstatus, WNOHANG);
        if (r == pid) return true;
        if (r < 0 && errno != EINTR) {
            waitpid(pid, &wstatus, 0);
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        usleep(1000);
    }

    // Timeout reached: stop the spinning tracee and record its RIP.
    if (syscall(SYS_tgkill, pid, pid, SIGSTOP) < 0)
        kill(pid, SIGSTOP);
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}

    if (WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) == PTRACE_TRAP_SIG) {
        // Tracee entered a syscall just as SIGSTOP raced; proceed normally.
        return true;
    }

    user_regs_struct regs{};
    if (WIFSTOPPED(wstatus)) {
        ptrace(PTRACE_GETREGS, pid, nullptr, &regs);
    }
    fprintf(stderr,
            "[watchdog] Guest spin/infinite loop detected on node %d "
            "(pid=%d, rip=0x%llx) after %lld ms without syscall\n",
            ptmc_state.cursor, static_cast<int>(pid),
            static_cast<unsigned long long>(regs.rip),
            static_cast<long long>(timeout_ms));
    detsim::resident::invalidate(pid);
    if (ptmc_state.cursor >= 0 && ptmc_state.cursor < NP)
        ptmc_state.status[ptmc_state.cursor] = dstatus_hung();
    return false;
}

int ExecutionEngine::do_single_syscall(pid_t pid, syscall_info& info,
                                       bool* out_was_local,
                                       bool* out_was_intra)
{
    if (out_was_local) *out_was_local = false;
    if (out_was_intra) *out_was_intra = false;
    // Check pending syscall metadata before completing it so we can classify
    // intra-process futex/pipe/eventfd completions accurately.
    bool pending_intra = false;
    if (out_was_intra && ptmc_state.cursor >= 0 && ptmc_state.cursor < NP) {
        const auto& child = ptmc_state.running_state.child[ptmc_state.cursor];
        for (const auto& thr : child.threads) {
            if (thr.physical_tid == pid && thr.pending_syscall &&
                thr.pending_syscall->phase != PendingPhase::Waiting) {
                const auto& p = *thr.pending_syscall;
                if (p.reason == PendingReason::Futex) {
                    pending_intra = true;
                } else if (p.reason == PendingReason::Io) {
                    const auto& fm = ptmc_state.fd_managers[ptmc_state.cursor];
                    const int fd = static_cast<int>(p.args[0]);
                    if (fm && fm->is_allocated(fd)) {
                        const FdType kind = fm->get_fd_type(fd);
                        pending_intra = (kind == FdType::PIPE || kind == FdType::EVENTFD);
                    }
                }
                break;
            }
        }
    }
    if (complete_pending_syscall(ptmc_state.cursor, pid, info)) {
        if (out_was_intra) *out_was_intra = pending_intra;
        return CKPT_YES;
    }
    int wstatus = 0;
    struct ptrace_syscall_info psi;

    // User instructions may change memory before the next syscall entry, and
    // an unsupported handler can throw after that advance. Invalidate the
    // old snapshot image before the first resume, not after handler success.
    if (ptmc_state.cursor >= 0 && ptmc_state.cursor < NP)
        ptmc_state.tracee_image_dirty[ptmc_state.cursor] = true;
    complete_thread_start(ptmc_state.cursor, pid);
    // Entry
    {
        detsim::resident::ProtectedResume user_instructions;
        ptrace_right(PTRACE_SYSCALL, pid, NULL, NULL);
    }
    if (!wait_for_user_syscall_entry(pid, wstatus)) {
        return CKPT_STOP;
    }

    // Handle signals
    if (WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) != PTRACE_TRAP_SIG) {
        if (!handle_signal(pid, wstatus)) {
            return CKPT_STOP;
        }
    }

    // Get syscall info
    ptrace_right(PTRACE_GET_SYSCALL_INFO, pid, (void*)sizeof(psi), &psi);
    if (psi.op != PTRACE_SYSCALL_INFO_ENTRY) {
        detsim::resident::invalidate(pid);
        LOG_ERROR("Expected syscall entry, got op=%d", psi.op);
        return CKPT_STOP;
    }

    user_regs_struct entry_regs{};
    ptrace_right(PTRACE_GETREGS, pid, nullptr, &entry_regs);
    // The kernel may truncate the reported syscall number to 32 bits; reject
    // noncanonical register values before applying the model route.
    if (entry_regs.orig_rax != psi.entry.nr ||
        psi.arch != AUDIT_ARCH_X86_64 || psi.entry.nr > INT_MAX ||
        (psi.entry.nr & 0x40000000ULL))
        throw std::runtime_error("Unsupported syscall ABI or syscall number");
    info.nr = static_cast<int>(psi.entry.nr);
    for (int i = 0; i < 6; i++) {
        info.args[i] = psi.entry.args[i];
    }

    // Entry handlers (notably clone/futex) must see this syscall, not the
    // previous syscall or an uninitialized argument buffer.
    syscall_dispatch::enter(pid, info.nr, info);
    // Classify before exit() mutates fd tables (or closes a descriptor).
    const bool syscall_is_global =
        syscall_dispatch::is_global_or_nondet_syscall(ptmc_state.cursor, info);
    const bool syscall_is_intra =
        syscall_dispatch::is_intra_process_syscall(ptmc_state.cursor, info);

    // Execute syscall
    {
        user_regs_struct selected{};
        __ptrace_syscall_info phase{};
        ptrace_right(PTRACE_GETREGS, pid, nullptr, &selected);
        ptrace_right(PTRACE_GET_SYSCALL_INFO, pid, reinterpret_cast<void*>(sizeof phase), &phase);
        const bool suppressed = phase.op == PTRACE_SYSCALL_INFO_ENTRY &&
            selected.orig_rax == static_cast<uint64_t>(-1);
        // Only an actually suppressed kernel call can preserve the RO proof.
        // Native calls, even apparently harmless queries, invalidate by default.
        detsim::resident::ProtectedResume suppressed_kernel(suppressed);
        ptrace_right(PTRACE_SYSCALL, pid, NULL, NULL);
    }

    // Normal exit handling
    waitpid(pid, &wstatus, 0);
    if (WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) != PTRACE_TRAP_SIG) {
        if (!handle_signal(pid, wstatus)) {
            return CKPT_STOP;
        }
    }

    ptrace_right(PTRACE_GET_SYSCALL_INFO, pid, (void*)sizeof(psi), &psi);
    if (psi.op != PTRACE_SYSCALL_INFO_EXIT) {
        detsim::resident::invalidate(pid);
        LOG_ERROR("Expected syscall exit, got op=%d", psi.op);
        return CKPT_STOP;
    }

    info.rval = psi.exit.rval;
    const int ckpt = syscall_dispatch::exit(pid, info);
    if (out_was_local) {
        *out_was_local = !syscall_is_global &&
                         ptmc_state.n_choose <= 1 &&
                         (ckpt == CKPT_YES || ckpt == CKPT_NO);
    }
    if (out_was_intra) {
        *out_was_intra = syscall_is_intra &&
                         ptmc_state.n_choose <= 1 &&
                         (ckpt == CKPT_YES || ckpt == CKPT_NO);
    }
    return ckpt;
}

int ExecutionEngine::execute_syscall(pid_t pid, syscall_info& info)
{
    return do_single_syscall(pid, info);
}

// Forward declare auto_mode from config
extern int auto_mode;

ExecResult ExecutionEngine::execute_step(const sys_state& state, syscall_info& info)
{
    int tracee_idx = ptmc_state.cursor;

    // Get thread manager for this tracee
    ThreadManager* tm = thread::get_manager(tracee_idx);
    if (!tm) {
        LOG_ERROR("No ThreadManager for tracee %d", tracee_idx);
        return ExecResult(ExecStatus::ERROR, CKPT_STOP, "No thread manager");
    }

    // Sync thread manager from saved state
    tm->sync_from_tracee_state(ptmc_state.running_state.child[tracee_idx]);

    // Scheduling derives solely from the archived unfinished-call state.
    sync_pending_blocked(tracee_idx);

    // In manual mode, only execute the currently selected thread
    if (!auto_mode) {
        int thread_idx = ptmc_state.current_thread_idx[tracee_idx];
        
        // Validate thread index
        if (thread_idx < 0 || thread_idx >= static_cast<int>(tm->thread_count())) {
            LOG_WARN("Invalid thread index %d, using thread 0", thread_idx);
            thread_idx = 0;
            ptmc_state.current_thread_idx[tracee_idx] = 0;
        }

        const ThreadSchedInfo* tinfo = tm->get_thread_info(thread_idx);
        if (!tinfo || tinfo->state != ThreadState::RUNNING) {
            LOG_INFO("Thread %d is not runnable (state=%d)", thread_idx, 
                     tinfo ? static_cast<int>(tinfo->state) : -1);
            return ExecResult(ExecStatus::DISCARD, CKPT_DISCARD, "Selected thread not runnable");
        }

        pid_t pid = tinfo->physical_tid;
        if (pid <= 0) {
            LOG_WARN("Invalid physical_tid %d for thread %d", pid, thread_idx);
            return ExecResult(ExecStatus::ERROR, CKPT_STOP, "Invalid physical TID");
        }

        // Execute syscall on this specific thread
        bool was_local = false;
        int result = do_single_syscall(pid, info, &was_local);

        switch (result) {
            case CKPT_NO:
                return ExecResult(ExecStatus::SUCCESS, CKPT_YES, "Syscall completed", was_local);
            case CKPT_DISCARD:
                return ExecResult(ExecStatus::DISCARD, CKPT_DISCARD, "Thread blocked", false);
            case CKPT_EXIT:
                return ExecResult(ExecStatus::EXIT, CKPT_EXIT, "Thread exited", false);
            case CKPT_STOP:
                return ExecResult(ExecStatus::CRASH, CKPT_STOP, "Process crashed", false);
            case CKPT_YES:
            default:
                return ExecResult(ExecStatus::SUCCESS, CKPT_YES, "Checkpoint saved", was_local);
        }
    }

    // Reference atom policy: one syscall boundary or pending completion per step.
    // CKPT_NO is a handler hint, not permission to swallow scheduling
    // points indefinitely (e.g. receive retries or getpid busy loops).
    // This does not expose shared-memory interleavings inside user code.
    // Try each thread until a runnable one is found.
    int num_threads = tm->thread_count();
    if (num_threads == 0) {
        num_threads = 1;
    }

    for (int attempt = 0; attempt < num_threads; attempt++) {
        int thread_idx = tm->current_thread();

        const ThreadSchedInfo* tinfo = tm->get_thread_info(thread_idx);
        if (!tinfo || tinfo->state != ThreadState::RUNNING) {
            if (tm->next_runnable_thread() < 0) {
                break;
            }
            continue;
        }

        pid_t pid = tinfo->physical_tid;
        if (pid <= 0) {
            LOG_WARN("Invalid physical_tid %d for thread %d", pid, thread_idx);
            tm->next_runnable_thread();
            continue;
        }

        // Handlers address per-thread state through this selected actor.
        // Round-robin may have skipped the saved current thread.
        ptmc_state.current_thread_idx[tracee_idx] = thread_idx;
        ptmc_state.running_state.child[tracee_idx].current_thread_idx = thread_idx;

        const auto& scfg = detsim::search::search_config();
        if (scfg.mt_canonical) {
            auto pick_canonical_thread = [](const tracee_state& child) -> int {
                int fallback = -1;
                for (size_t i = 0; i < child.threads.size(); ++i) {
                    const auto& thr = child.threads[i];
                    if (!thr.alive || thr.physical_tid <= 0)
                        continue;
                    if (thr.pending_syscall &&
                        thr.pending_syscall->phase == PendingPhase::Waiting)
                        continue;
                    if (thr.pending_syscall &&
                        (thr.pending_syscall->phase == PendingPhase::Ready ||
                         thr.pending_syscall->phase == PendingPhase::Retry))
                        return static_cast<int>(i);
                    if (fallback < 0)
                        fallback = static_cast<int>(i);
                }
                return fallback;
            };

            const int limit = std::max(1, scfg.mt_inner_step_limit);
            bool all_local = true;
            int result = CKPT_YES;
            int cur_idx = thread_idx;
            pid_t cur_pid = pid;

            for (int step = 0; step < limit; ++step) {
                if (step > 0) {
                    ptmc_state.n_choose = 0;
                    cur_idx = pick_canonical_thread(ptmc_state.running_state.child[tracee_idx]);
                    if (cur_idx < 0) {
                        result = CKPT_YES;
                        break;
                    }
                    cur_pid = ptmc_state.running_state.child[tracee_idx].threads[cur_idx].physical_tid;
                    if (cur_pid <= 0) {
                        result = CKPT_YES;
                        break;
                    }
                }
                ptmc_state.current_thread_idx[tracee_idx] = cur_idx;
                ptmc_state.running_state.child[tracee_idx].current_thread_idx = cur_idx;

                bool was_local = false;
                bool was_intra = false;
                result = do_single_syscall(cur_pid, info, &was_local, &was_intra);
                all_local = all_local && was_local;
                if (cur_idx >= 0 && cur_idx < MAX_THREADS_PER_PROCESS)
                    ptmc_state.running_state.child[tracee_idx].si[cur_idx] = info;

                refresh_futex_pending(tracee_idx);
                {
                    auto& cur_child = ptmc_state.running_state.child[tracee_idx];
                    const auto& fm = ptmc_state.fd_managers[tracee_idx];
                    if (fm) {
                        for (auto& thr : cur_child.threads) {
                            if (!thr.alive || !thr.pending_syscall) continue;
                            auto& p = *thr.pending_syscall;
                            if (p.reason != PendingReason::Io || p.phase == PendingPhase::Ready) continue;
                            const int pfd = static_cast<int>(p.args[0]);
                            if (!fm->is_allocated(pfd)) continue;
                            const FdType kind = fm->get_fd_type(pfd);
                            if (kind != FdType::PIPE && kind != FdType::EVENTFD) continue;
                            syscall_info call{};
                            call.nr = p.nr;
                            std::copy(std::begin(p.args), std::end(p.args), call.args);
                            p.phase = io_retry_ready(tracee_idx, call) ? PendingPhase::Retry : PendingPhase::Waiting;
                        }
                    }
                }
                sync_pending_blocked(tracee_idx);
                tm->sync_from_tracee_state(ptmc_state.running_state.child[tracee_idx]);

                if (result == CKPT_STOP)
                    return ExecResult(ExecStatus::CRASH, CKPT_STOP, "Process crashed", false);
                if (result == CKPT_DISCARD) {
                    if (step == 0)
                        return ExecResult(ExecStatus::DISCARD, CKPT_DISCARD, "Thread blocked", false);
                    result = CKPT_YES;
                    break;
                }
                if (result == CKPT_EXIT) {
                    if (tm->all_threads_exited()) {
                        ptmc_state.status[tracee_idx] = dstatus_exit(0);
                        return ExecResult(ExecStatus::EXIT, CKPT_EXIT, "All threads exited", false);
                    }
                    // Individual thread exited while siblings remain; continue macro-step.
                    result = CKPT_YES;
                    continue;
                }
                if (!was_intra || ptmc_state.n_choose > 1)
                    break;
                if (step + 1 >= limit)
                    break;
                if (pick_canonical_thread(ptmc_state.running_state.child[tracee_idx]) < 0)
                    break;
            }

            return ExecResult(ExecStatus::SUCCESS, CKPT_YES, "Canonical step completed", all_local);
        }

        const int limit = scfg.macro_step ? scfg.macro_step_limit : 1;
        bool all_local = true;
        int result = CKPT_YES;

        for (int step = 0; step < limit; ++step) {
            if (step > 0) {
                ptmc_state.n_choose = 0;
            }
            bool was_local = false;
            result = do_single_syscall(pid, info, &was_local);
            all_local = all_local && was_local;
            ptmc_state.running_state.child[tracee_idx].si[thread_idx] = info;

            if (result != CKPT_YES && result != CKPT_NO)
                break;
            if (!was_local)
                break;
            if (step + 1 >= limit)
                break;

            const auto& child_threads = ptmc_state.running_state.child[tracee_idx].threads;
            if (thread_idx < 0 || thread_idx >= static_cast<int>(child_threads.size()))
                break;
            const auto& cur_thread = child_threads[thread_idx];
            if (!cur_thread.alive ||
                (cur_thread.pending_syscall &&
                 cur_thread.pending_syscall->phase == PendingPhase::Waiting))
                break;
        }

        switch (result) {
            case CKPT_NO:
                return ExecResult(ExecStatus::SUCCESS, CKPT_YES, "Syscall completed", all_local);
            case CKPT_DISCARD:
                return ExecResult(ExecStatus::DISCARD, CKPT_DISCARD, "Thread blocked", false);
            case CKPT_EXIT:
                return ExecResult(ExecStatus::EXIT, CKPT_EXIT, "Process exited", false);
            case CKPT_STOP:
                return ExecResult(ExecStatus::CRASH, CKPT_STOP, "Process crashed", false);
            case CKPT_YES:
            default:
                return ExecResult(ExecStatus::SUCCESS, CKPT_YES, "Checkpoint saved", all_local);
        }
    }

    if (tm->all_threads_exited()) {
        ptmc_state.status[tracee_idx] = dstatus_exit(0);
        return ExecResult(ExecStatus::EXIT, CKPT_EXIT, "All threads exited");
    }

    LOG_WARN("All threads blocked, possible deadlock");
    return ExecResult(ExecStatus::DISCARD, CKPT_DISCARD, "All threads waiting");
}
void ExecutionEngine::on_thread_created(pid_t parent_pid, pid_t new_tid,
                                        uint64_t clone_flags, uint64_t stack_addr)
{
    int tracee_idx = ptmc_state.cursor;
    ThreadManager* tm = thread::get_manager(tracee_idx);

    if (tm) {
        int idx = tm->add_thread(new_tid, clone_flags, stack_addr, parent_pid, false);
        LOG_INFO("Added thread %d (TID %d) to tracee %d", idx, new_tid, tracee_idx);
    }

    // Also update tracee_state
    auto& child_state = ptmc_state.running_state.child[tracee_idx];
    child_state.add_thread(new_tid, clone_flags, stack_addr, parent_pid, false);
}

bool ExecutionEngine::on_thread_exit(pid_t pid, pid_t wait_result, int wstatus,
                                     syscall_info& si)
{
    if (!(wait_result == pid && (WIFEXITED(wstatus) || WIFSIGNALED(wstatus)))) {
        return false;
    }

    int tracee_idx = ptmc_state.cursor;
    ThreadManager* tm = thread::get_manager(tracee_idx);

    if (tm) {
        tm->mark_exited(pid);
    }

    // Also update tracee_state
    auto& child_state = ptmc_state.running_state.child[tracee_idx];

    // Find and remove thread
    for (size_t i = 0; i < child_state.threads.size(); i++) {
        if (child_state.threads[i].physical_tid == pid) {
            int virtual_tid = i + 1;
            child_state.remove_thread(virtual_tid);
            ptmc_state.thread_exited[tracee_idx][i] = true;
            LOG_INFO("Thread %d (PID %d) exited", virtual_tid, pid);
            break;
        }
    }

    si.rval = 0;
    return true;
}

pid_t ExecutionEngine::get_current_tid(int tracee_idx) const
{
    ThreadManager* tm = thread::get_manager(tracee_idx);
    return tm ? tm->get_current_physical_tid() : -1;
}

int ExecutionEngine::get_current_thread_idx(int tracee_idx) const
{
    ThreadManager* tm = thread::get_manager(tracee_idx);
    return tm ? tm->current_thread() : 0;
}

bool ExecutionEngine::has_runnable_threads(int tracee_idx) const
{
    ThreadManager* tm = thread::get_manager(tracee_idx);
    return tm ? tm->has_runnable_threads() : false;
}

bool ExecutionEngine::all_threads_exited(int tracee_idx) const
{
    ThreadManager* tm = thread::get_manager(tracee_idx);
    return tm ? tm->all_threads_exited() : false;
}

bool ExecutionEngine::advance_to_next_thread(int tracee_idx)
{
    ThreadManager* tm = thread::get_manager(tracee_idx);
    if (!tm) return false;

    int next = tm->next_runnable_thread();
    return next >= 0;
}

/* ======================================================================
 * Global Execution Engine
 * ====================================================================== */

static ExecutionEngine g_engine;

namespace exec {

void init_all()
{
    thread::init_all(ptmc_state);
    sig::init();
    syscall_dispatch::init();

    for (int i = 0; i < NP; i++) {
        g_engine.init_tracee(i);
    }

    LOG_INFO("ExecutionEngine initialized for %d tracees", NP);
}

ExecutionEngine* get_engine()
{
    return &g_engine;
}

void cleanup()
{
    thread::cleanup_all();
}

} // namespace exec
