/*
 * commands.cpp - CLI command handlers
 */

#include "commands.h"
#include "runtime_profile.h"
#include "scheduler.h"
#include "search/parallel.h"
#include "state/state_transition.h"
#include "engine/pending_syscall.h"
#include "engine/thread_pool.h"
#include "proc_status.h"
#include <charconv>
#include <unistd.h>
#include <set>
#include <unordered_set>
#include <string_view>
#include <cctype>
#include "state/state.h"
#include "state/state_view.h"
#include "state/state_store.h"
#include "state/sysstate_store.h"
#include "user_plugin.h"
#include <nlohmann/json.hpp>
#include <charconv>
#include <sstream>
#include <string_view>
#include <cctype>
#include "user_plugin.h"
#include "monitor.h"
#include "guest.h"
#include "fs/fsstate.h"
#include "net/sockstate.h"
#include "log_wrapper.h"
#include "ncurses_ui.h"
#include "utils.h"
#include <nlohmann/json.hpp>
#include <readline/readline.h>
#include <readline/history.h>
#include <cstring>
#include <cstdlib>

#include <cstdio>
#include <sstream>
#include <arpa/inet.h>
#include <netinet/in.h>

/* Defined in expr.cpp */
long expr(const char *e, bool *success);
void expr_print(const char *e);

/* Defined in dwarf.cpp */
void dwarf_print_stack_trace(int pid);
bool dwarf_set_frame(int frame_id);
int dwarf_get_current_frame(void);
void dwarf_print_local_vars(int pid);

/* Defined in config.cpp */
extern int auto_mode;
extern char *cfg_file;
extern char *log_file;

/* ======================================================================
 * Shared Command Helpers
 * ====================================================================== */

namespace {

const char *pending_phase_name(PendingPhase phase) {
    switch (phase) {
        case PendingPhase::Waiting: return "waiting";
        case PendingPhase::Retry: return "retry";
        default: return "ready";
    }
}

const char *pending_reason_name(PendingReason reason) {
    switch (reason) {
        case PendingReason::Futex: return "futex";
        case PendingReason::Io: return "io";
        default: return "timer";
    }
}

std::string pending_syscall_text(const PendingSyscall &pending) {
    std::string text = std::string(pending_reason_name(pending.reason)) + ":" +
        pending_phase_name(pending.phase) + " " +
        (pending.nr >= 0 && pending.nr < 450 && syscalls[pending.nr]
            ? syscalls[pending.nr] : "unknown");
    if (pending.deadline) {
        char deadline[96];
        snprintf(deadline, sizeof(deadline), " deadline=%lld.%09lld",
                 (long long)pending.deadline->sec, pending.deadline->nsec);
        text += deadline;
    }
    if (pending.phase == PendingPhase::Ready) {
        text += " result=" + std::to_string(pending.result);
    }
    return text;
}

struct JsonDiffOptions {
    bool brief = false;
    size_t max = 10;
    size_t count = 0;
};

std::string compact_json(const nlohmann::json &value) {
    std::string text = value.dump();
    if (text.size() > 120) text = text.substr(0, 117) + "...";
    return text;
}

void json_diff(const nlohmann::json &left, const nlohmann::json &right,
               const std::string &path, JsonDiffOptions &options) {
    if (options.count >= options.max) return;
    if (options.brief) {
        if (left != right) {
            ++options.count;
            detsim::ui::ui_printf("%s: differs\n", path.c_str());
        }
        return;
    }
    if (left.type() != right.type()) {
        ++options.count;
        detsim::ui::ui_printf("%s: %s != %s\n", path.c_str(), compact_json(left).c_str(),
                              compact_json(right).c_str());
        return;
    }
    if (left.is_object()) {
        for (auto it = left.begin(); it != left.end(); ++it) {
            if (options.count >= options.max) return;
            const std::string child = path + "/" + it.key();
            if (!right.contains(it.key())) {
                ++options.count;
                detsim::ui::ui_printf("%s: %s missing\n", child.c_str(),
                                      compact_json(*it).c_str());
            } else {
                json_diff(*it, right[it.key()], child, options);
            }
        }
        for (auto it = right.begin(); it != right.end(); ++it) {
            if (options.count >= options.max) return;
            if (!left.contains(it.key())) {
                ++options.count;
                detsim::ui::ui_printf("%s/%s: %s added\n", path.c_str(), it.key().c_str(),
                                      compact_json(*it).c_str());
            }
        }
        return;
    }
    if (left.is_array() && right.is_array()) {
        const size_t common = std::min(left.size(), right.size());
        for (size_t i = 0; i < common; ++i) {
            if (options.count >= options.max) return;
            json_diff(left[i], right[i], path + "/" + std::to_string(i), options);
        }
        if (left.size() != right.size()) {
            ++options.count;
            detsim::ui::ui_printf("%s: array size %zu != %zu\n", path.c_str(),
                                  left.size(), right.size());
        }
        return;
    }
    if (left != right) {
        detsim::ui::ui_printf("%s: %s != %s\n", path.c_str(),
                              compact_json(left).c_str(), compact_json(right).c_str());
        ++options.count;
    }
}
}

/* ======================================================================
 * Command Table
 * ====================================================================== */

static CommandEntry cmd_table[] = {
    {"help", "Display information about all supported commands", cmd_help},
    {"bfs", "Perform breadth-first search from current state [--quiet]", cmd_bfs},
    {"dfs", "Perform depth-first search from current state <depth> [--quiet]", cmd_dfs},
    {"rand", "Perform random search from current state <depth> [--quiet]", cmd_rand},
    {"guided", "Perform novelty-guided priority search [depth] [--max-states N] [--quiet]", cmd_guided},
    {"pct", "Perform PCT walk search <depth> <bug_depth> [runs] [--seed S] [--quiet]", cmd_pct},
    {"hybrid", "Two-stage PCT + BFS search <walk_depth> <bug_depth> <walks> <bfs_depth> [--max-waypoints W] [--seed S] [--quiet]", cmd_hybrid},
    {"crash", "Crash and restart node <node> [clean|powerloss]", cmd_crash},
    {"net", "Network partition control: net <isolate|heal> <node> | net status", cmd_net},
    {"q", "Exit ptraceMC", cmd_q},
    {"si", "Step selected actor [NONNEGATIVE_CHOICE|timeout]", cmd_si},
    {"sw", "Switch control focus on the n-th process", cmd_sw},
    {"thread", "Switch to thread N in current process (thread to list)", cmd_thread},
    {"pending", "List blocked/ready syscalls, deadlines and runnable actors", cmd_pending},
    {"inspect", "Print saved process/thread/resource JSON (inspect [PROCESS])", cmd_inspect},
    {"plugins", "List loaded user plugins and current plugin shadow bytes", cmd_plugins},
    {"parallel", "Explore a shared frontier (parallel <N> <depth> --strategy dfs|bfs|priority)", cmd_parallel},
    {"tree", "Print recorded search edges (source target process choice thread)", cmd_tree},
    {"load", "Load state of given StateHash", cmd_load},
    {"info", "Display current state history", cmd_info},
    {"batch", "Read command list from file", cmd_batch},
    {"p", "Calculate expression", cmd_p},
    {"x", "Examine memory: x/[count][format][size] <addr> (formats: x,d,u,o,t,c,s; sizes: b,h,w,g)", cmd_x},
    {"bt", "Print backtrace with arguments [thread slot]", cmd_bt},
    {"frame", "Select stack frame", cmd_frame},
    {"locals", "Show local variables in current frame", cmd_locals},
    {"ls", "List files in current node's filesystem", cmd_ls},
    {"stat", "Show stat of files matching pattern", cmd_stat},
    {"hexdump", "Hexdump of a file (c: continue, q: quit)", cmd_hexdump},
    {"diff", "Compare two saved StateView JSONs [--brief] [--max-diff=N] H1 H2", cmd_diff},
};

const CommandEntry* get_command_table() {
    return cmd_table;
}

size_t get_command_count() {
    return sizeof(cmd_table) / sizeof(cmd_table[0]);
}

const CommandEntry* find_command(const char *name) {
    for (size_t i = 0; i < get_command_count(); i++) {
        if (strcmp(name, cmd_table[i].name) == 0) {
            return &cmd_table[i];
        }
    }
    return nullptr;
}

/* ======================================================================
 * Readline Interface
 * ====================================================================== */

static char *line_read = NULL;
static bool g_in_batch_mode = false;

bool is_batch_mode() {
    return g_in_batch_mode;
}

bool stdin_is_background_tty() {
    if (!isatty(STDIN_FILENO)) return false;
    pid_t fg = tcgetpgrp(STDIN_FILENO);
    return fg > 0 && fg != getpgrp();
}

char* read_line(const char *prompt) {
    if (line_read) {
        free(line_read);
        line_read = NULL;
    }

    if (stdin_is_background_tty()) {
        return NULL;
    }
    if (!isatty(STDIN_FILENO)) {
        rl_catch_signals = 0;
    }

    line_read = readline(prompt);

    if (line_read && *line_read) {
        add_history(line_read);
    }

    return line_read;
}

void cleanup_readline() {
    if (line_read) {
        free(line_read);
        line_read = NULL;
    }
    clear_history();
}

/* ======================================================================
 * Command Parsing and Execution
 * ====================================================================== */

int execute_command_line(char *cmd_line) {
    char *str_end = cmd_line + strlen(cmd_line);
    char *cmd = strtok(cmd_line, " \t\r\n");
    if (cmd == NULL) {
        return 0;
    }

    const CommandEntry *entry = find_command(cmd);
    if (entry == nullptr) {
        detsim::ui::ui_printf("Unknown command '%s'\n", cmd);
        return 0;
    }

    char *args = cmd + strlen(cmd) + 1;
    if (args >= str_end) {
        args = nullptr;
    } else {
        while (*args && isspace(static_cast<unsigned char>(*args))) args++;
        if (*args == '\0') args = nullptr;
    }

    const int result = entry->handler(args);
    refresh_thread_panel();
    return result;
}

/* ======================================================================
 * Basic Commands
 * ====================================================================== */

void show_welcome() {
    detsim::ui::ui_printf("Build time: %s, %s\n", __TIME__, __DATE__);
    detsim::ui::ui_printf("Welcome to ptraceMC!\n");
    detsim::ui::ui_printf("For help, type \"help\"\n");
}

int cmd_help(char *args) {
    if (args == NULL || *args == '\0') {
        for (size_t i = 0; i < get_command_count(); i++) {
            detsim::ui::ui_printf("%s - %s\n", cmd_table[i].name, cmd_table[i].description);
        }
    } else {
        const CommandEntry *entry = find_command(args);
        if (entry) {
            detsim::ui::ui_printf("%s - %s\n", entry->name, entry->description);
        } else {
            detsim::ui::ui_printf("Unknown command '%s'\n", args);
        }
    }
    return 0;
}

int cmd_q(char *args) {
    (void)args;
    ptmc_state.state = PTMC_QUIT;
    detsim::ui::request_ui_exit();
    return -1;
}

/* ======================================================================
 * Execution Control Commands
 * ====================================================================== */

int cmd_si(char *args) {
    int cursor = ptmc_state.cursor;
    if (cursor < 0 || cursor >= NP) {
        detsim::ui::ui_printf("cursor = %d, out of range [0, %d). Please set again.\n",
                              cursor, NP);
        return 0;
    }

    std::string_view text = args ? args : "";
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    TransitionAction action = TransitionAction::Normal;
    if (!text.empty() && text != "timeout") {
        int choice = -1;
        const auto parsed = std::from_chars(text.data(), text.data()+text.size(), choice);
        if (text.front() < '0' || text.front() > '9' || parsed.ec != std::errc{} ||
            parsed.ptr != text.data()+text.size() || choice < 0) {
            detsim::ui::ui_printf("Usage: si [NONNEGATIVE_CHOICE|timeout]\n");
            return 0;
        }
        ptmc_state.batch_choice_preset = choice;
    } else if (text == "timeout") {
        action = TransitionAction::Timeout;
    }
    try {
        int ret = load_exec_store(action);
        if (ret == 0 && action == TransitionAction::Timeout)
            detsim::ui::ui_printf("Timeout completed.\n");
        if (ret != -1)
            show_syscall(ptmc_state.pids[cursor], ptmc_state.running_state.ts_hash[cursor]);
    } catch (const ActionRejected& error) {
        detsim::ui::ui_printf("%s action rejected: %s\n",
                              action == TransitionAction::Timeout ? "Timeout" : "Step",
                              error.what());
    }
    return 0;
}

int cmd_sw(char *args) {
    if (args == NULL) {
        detsim::ui::ui_printf("Please provide a process number\n");
        return 0;
    }
    int proc = atoi(args);
    if (proc < 0 || proc >= NP) {
        detsim::ui::ui_printf("Invalid process number %d (must be 0-%d)\n", proc, NP - 1);
        return 0;
    }
    ptmc_state.cursor = proc;
    detsim::ui::ui_printf("Switched to process %d (pid=%d)\n", proc, ptmc_state.pids[proc]);
    return 0;
}

int cmd_thread(char *args) {
    int tracee_idx = ptmc_state.cursor;
    if (tracee_idx < 0 || tracee_idx >= NP) {
        detsim::ui::ui_printf("No process selected\n");
        return 0;
    }

    auto &threads = ptmc_state.running_state.child[tracee_idx].threads;

    if (args == NULL || strlen(args) == 0) {
        int current = ptmc_state.current_thread_idx[tracee_idx];
        detsim::ui::ui_printf("Threads in process %d (pid=%d):\n", tracee_idx,
                              ptmc_state.pids[tracee_idx]);
        if (threads.empty()) {
            detsim::ui::ui_printf("  (single-threaded, main thread only)\n");
        } else {
            for (size_t i = 0; i < threads.size(); i++) {
                const char *marker = (i == (size_t)current) ? "*" : " ";
                detsim::ui::ui_printf("%s [%zu] TID %d %s\n", marker, i, threads[i].tid,
                                      threads[i].is_main ? "(main)" : "");
            }
        }
        return 0;
    }

    int thread_idx = atoi(args);
    if (thread_idx < 0 || threads.empty() || thread_idx >= (int)threads.size()) {
        detsim::ui::ui_printf("Invalid thread index %d (must be 0-%zu)\n",
                              thread_idx, threads.size() ? threads.size() - 1 : 0);
        return 0;
    }

    ptmc_state.current_thread_idx[tracee_idx] = thread_idx;
    ptmc_state.running_state.child[tracee_idx].current_thread_idx = thread_idx;
    detsim::ui::ui_printf("Switched to thread %d (TID=%d) in process %d\n",
                          thread_idx, threads[thread_idx].tid, tracee_idx);
    return 0;
}

int cmd_pending(char *args) {
    (void)args;
    if (ptmc_state.running_state.property_failed) {
        detsim::ui::ui_printf("Terminal property failure; no runnable actors.\n");
        return 0;
    }
    int waiting = 0, ready = 0, actors = 0;
    for (int process = 0; process < NP; ++process) {
        if (DISDEAD(ptmc_state.running_state.status[process])) continue;
        const auto &threads = ptmc_state.running_state.child[process].threads;
        for (size_t slot = 0; slot < threads.size(); ++slot) {
            const auto &thread = threads[slot];
            if (!thread.alive) continue;
            if (!thread.pending_syscall) {
                ++actors;
                continue;
            }
            const auto &pending = *thread.pending_syscall;
            detsim::ui::ui_printf("PROC %d THREAD %zu TID %d %s\n", process, slot,
                                  thread.tid, pending_syscall_text(pending).c_str());
            if (pending.phase == PendingPhase::Waiting) ++waiting;
            else if (pending.phase == PendingPhase::Retry) ++ready;
        }
    }
    detsim::ui::ui_printf("Runnable actors: %d; waiting: %d; ready/retry: %d\n", actors,
                          waiting, ready);
    return 0;
}

int cmd_inspect(char *args) {
    int process = ptmc_state.cursor;
    if (args && *args) {
        char *end = nullptr;
        long value = strtol(args, &end, 10);
        while (end && *end && std::isspace(static_cast<unsigned char>(*end))) ++end;
        if (!end || *end || value < 0 || value >= NP) {
            detsim::ui::ui_printf("Usage: inspect [PROCESS]\n");
            return 0;
        }
        process = static_cast<int>(value);
    }
    if (process < 0 || process >= NP) {
        detsim::ui::ui_printf("Usage: inspect [PROCESS] (no process selected)\n");
        return 0;
    }
    try {
        detsim::StateView view(ptmc_state.running_state);
        const auto text = view.inspect_json(static_cast<size_t>(process));
        const auto json = nlohmann::json::parse(text);
        detsim::ui::ui_printf("%s\n", json.dump(2).c_str());
    } catch (const std::exception &error) {
        detsim::ui::ui_printf("inspect unavailable: %s\n", error.what());
    }
    return 0;
}

int cmd_plugins(char *args) {
    (void)args;
    detsim::ui::ui_printf("%s", detsim::user_plugin::describe().c_str());
    const auto &state = ptmc_state.running_state;
    size_t captured = 0;
    for (int node = 0; node < NP; ++node) captured += state.user_state[node].size();
    detsim::ui::ui_printf("Current user state: %zu bytes across %d processes\n", captured, NP);
    for (int node = 0; node < NP; ++node)
        detsim::ui::ui_printf("  process %d: %zu bytes\n", node, state.user_state[node].size());
    return 0;
}

int cmd_tree(char *args) {
    (void)args;
    if (state_tree.empty()) {
        detsim::ui::ui_printf("No recorded search edges.\n");
        return 0;
    }
    for (const auto &[target, edge] : state_tree) {
        detsim::ui::ui_printf("EDGE %016lx %016lx %d %d %d\n",
                              std::get<0>(edge), target, std::get<1>(edge),
                              std::get<2>(edge), std::get<3>(edge));
    }
    return 0;
}

int cmd_parallel(char *args) {
    using namespace detsim::search;
    const char *usage = "Usage: parallel <workers 1..32> <depth> [--strategy dfs|bfs|priority] [--storage shared|durable] [--worker-placement none|same-cpu] [--worker-locality none|roots] [--retries N] [--timeout-ms N]\n";
    std::istringstream input(args ? args : "");
    Options options;
    auto number = [](const std::string& text, uint64_t& value) {
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        return !text.empty() && result.ec == std::errc{} && result.ptr == text.data() + text.size();
    };
    std::string workers, depth, flag;
    uint64_t count = 0;
    if (!(input >> workers >> depth) || !number(workers, count) || count < 1 || count > 32 ||
        !number(depth, options.depth)) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    options.workers = static_cast<unsigned>(count);
    while (input >> flag) {
        std::string value;
        const auto equals = flag.find('=');
        if (equals != std::string::npos) { value = flag.substr(equals + 1); flag.resize(equals); }
        else if (!(input >> value)) { detsim::ui::ui_printf("%s", usage); return 1; }
        if (flag == "--strategy" && (value == "dfs" || value == "bfs" || value == "priority")) {
            options.policy = value == "dfs" ? Policy::Dfs :
                             value == "bfs" ? Policy::Bfs : Policy::Priority;
        } else if (flag == "--storage" && (value == "shared" || value == "durable")) {
            options.storage = value == "shared" ? Options::Storage::Shared : Options::Storage::Durable;
        } else if (flag == "--worker-placement" && (value == "none" || value == "same-cpu")) {
            options.worker_placement = value == "none" ? Options::WorkerPlacement::None : Options::WorkerPlacement::SameCpu;
        } else if (flag == "--worker-locality" && (value == "none" || value == "roots")) {
            options.worker_locality = value == "none" ? Options::WorkerLocality::None : Options::WorkerLocality::Roots;
        } else if (flag == "--retries" && number(value, count) && count <= 100) {
            options.retries = static_cast<unsigned>(count);
        } else if (flag == "--timeout-ms" && number(value, count) && count >= 1 && count <= 3600000) {
            options.timeout_ms = static_cast<int>(count);
        } else { detsim::ui::ui_printf("%s", usage); return 1; }
    }
    const Report report = run_parallel(ptmc_state.running_state, options);
    const char *status = "failed";
    switch (report.status) {
        case ParallelStatus::Complete: status = "complete"; break;
        case ParallelStatus::Bounded: status = "bounded"; break;
        case ParallelStatus::Violation: status = "violation"; break;
        case ParallelStatus::Failed: break;
    }
    const char *strategy_name = options.policy == Policy::Dfs ? "dfs" :
                                options.policy == Policy::Bfs ? "bfs" : "priority";
    nlohmann::json receipt = {{"schema", 1}, {"status", status}, {"workers", options.workers},
        {"strategy", strategy_name}, {"depth", options.depth},
        {"unique_abstract_states", report.unique_abstract_states},
        {"nodes", report.nodes}, {"edges", report.edges}, {"attempted_edges", report.attempted_edges}, {"retries", report.retries},
        {"leases", report.frontier.leased}, {"expansions", report.frontier.committed},
        {"duplicates", report.frontier.duplicates}, {"seconds", report.elapsed_seconds},
        {"storage", options.storage == Options::Storage::Shared ? "shared" : "durable"},
        {"worker_placement", options.worker_placement == Options::WorkerPlacement::None ? "none" : "same-cpu"},
        {"local_completions", report.local_completions},
        {"worker_locality", report.worker_locality == Options::WorkerLocality::None ? "none" : "roots"},
        {"locality_requests",report.locality_requests},{"locality_candidates",report.locality_candidates},
        {"locality_original_overlap",report.locality_original_overlap},{"locality_selected_overlap",report.locality_selected_overlap},
        {"locality_selection_seconds",report.locality_selection_seconds},
        {"remote_tasks_with_history",report.remote_tasks_with_history},
        {"remote_original_overlap",report.remote_original_overlap},{"remote_selected_overlap",report.remote_selected_overlap},
        {"property_violation", report.property_violation},
        {"artifacts", report.artifacts}, {"error", report.error}};
    if (report.violation_state) receipt["violation_state"] = *report.violation_state;
    detsim::ui::ui_printf("PARALLEL_RESULT %s\n", receipt.dump().c_str());
    return report.status == ParallelStatus::Failed ? 1 : 0;
}

int cmd_load(char *args) {
    if (args == NULL) {
        detsim::ui::ui_printf(
            "Usage: load [--adopt|--adopt-threads] <hash_prefix>\n");
        return 1;
    }

    std::istringstream input(args);
    std::string token;
    std::string prefix;
    bool adopt = false;
    bool adopt_threads = false;
    while (input >> token) {
        if (token == "--adopt") {
            adopt = true;
        } else if (token == "--adopt-threads") {
            adopt = true;
            adopt_threads = true;
        } else if (prefix.empty()) {
            prefix = token;
        } else {
            detsim::ui::ui_printf(
                "Usage: load [--adopt|--adopt-threads] <hash_prefix>\n");
            return 1;
        }
    }
    if (prefix.empty()) {
        detsim::ui::ui_printf(
            "Usage: load [--adopt|--adopt-threads] <hash_prefix>\n");
        return 1;
    }

    SysStateStore &store = SysStateStore::instance();
    std::vector<hash_type> matches = store.find_by_prefix(prefix);

    if (matches.size() == 1) {
        sys_state state(matches[0]);
        if (adopt) {
            if (ptmc_state.model_identity.empty() ||
                state.model_identity != ptmc_state.model_identity) {
                detsim::ui::ui_printf("Load rejected: snapshot execution model differs\n");
                return 0;
            }
            for (int i = 0; i < NP; ++i) {
                if (!detsim::tracee_has_fixed_layout(ptmc_state.pids[i])) {
                    detsim::ui::ui_printf(
                        "Load --adopt rejected: process %d is not fixed-layout; "
                        "use RuntimeProfile.fixed_layout=true or launch both with `setarch x86_64 -R`\n", i);
                    return 0;
                }
            }
            /* An adopting worker has bootstrapped the same executable but has no
             * capture provenance for the seed's snapshot. Require the local
             * logical thread layout to match exactly, then bind its carriers.
             * --adopt-threads grows/reuses parked carriers for saved layouts,
             * including main-dead and repeated imports. */
            if (!adopt_threads) {
                for (int i = 0; i < NP; ++i) {
                    const auto &current = ptmc_state.running_state.child[i].threads;
                    const auto &target = state.child[i].threads;
                    if (current.size() != target.size() || current.empty()) {
                        detsim::ui::ui_printf(
                            "Load --adopt rejected: process %d thread layout differs\n", i);
                        return 0;
                    }
                    for (size_t j = 0; j < current.size(); ++j) {
                        if (current[j].tid != target[j].tid ||
                            current[j].alive != target[j].alive ||
                            current[j].is_main != target[j].is_main) {
                            detsim::ui::ui_printf(
                                "Load --adopt rejected: process %d thread layout differs\n", i);
                            return 0;
                        }
                    }
                }
            }
            for (int i = 0; i < NP; ++i)
                prepare_thread_pool(i, ptmc_state.running_state.child[i]);
            for (int i = 0; i < NP; ++i) {
                if (adopt_threads)
                    adopt_snapshot_threads(i, state.ts_hash[i], state.child[i]);
                else
                    adopt_snapshot_bindings(i, state.ts_hash[i], state.child[i]);
            }
        }
        // Explicit debugger loads observe live state again, including edits
        // made outside an automatic closed-execution interval.
        detsim::resident::invalidate_all();
        for (int node = 0; node < NP; ++node) ptmc_state.tracee_image_dirty[node] = true;
        state.recover_running_state();
        detsim::ui::ui_printf("Loaded state %016lx%s\n", matches[0],
                              adopt_threads ? " (adopted multi-thread cross-process bindings)" :
                              adopt ? " (adopted cross-process bindings)" : "");
    } else if (matches.size() == 0) {
        detsim::ui::ui_printf("No state found with prefix '%s'\n", prefix.c_str());
    } else {
        detsim::ui::ui_printf("Multiple states match prefix '%s':\n", prefix.c_str());
        for (size_t i = 0; i < matches.size() && i < 10; i++) {
            detsim::ui::ui_printf("  %016lx\n", matches[i]);
        }
        if (matches.size() > 10) {
            detsim::ui::ui_printf("  ... and %zu more\n", matches.size() - 10);
        }
    }
    return 0;
}

/* ======================================================================
 * Exploration Commands
 * ====================================================================== */

namespace {
// Display policy belongs to the command, including every scheduler early return.
struct SearchDisplayScope {
    int previous_auto = auto_mode;
    bool previous_history = syscall_history_enabled;
    explicit SearchDisplayScope(bool quiet) {
        auto_mode = 1;
        syscall_history_enabled = !quiet;
    }
    ~SearchDisplayScope() {
        auto_mode = previous_auto;
        syscall_history_enabled = previous_history;
    }
};

bool parse_search_args(char* args, bool needs_depth, int& depth, bool& quiet) {
    std::istringstream input(args ? args : "");
    std::string token;
    if (needs_depth) {
        if (!(input >> depth) || depth <= 0) return false;
    }
    if (input >> token) {
        if (token != "--quiet") return false;
        quiet = true;
        if (input >> token) return false;
    }
    return true;
}
}

int cmd_bfs(char *args) {
    int depth = 0; bool quiet = false;
    if (!parse_search_args(args, false, depth, quiet)) {
        detsim::ui::ui_printf("Usage: bfs [--quiet]\n");
        return 1;
    }
    SearchDisplayScope display(quiet);
    exec_bfs();
    return 0;
}

int cmd_dfs(char *args) {
    int depth = 0; bool quiet = false;
    if (!parse_search_args(args, true, depth, quiet)) {
        detsim::ui::ui_printf("Usage: dfs <depth> [--quiet]\n");
        return 1;
    }
    SearchDisplayScope display(quiet);
    return exec_dfs(depth);
}

int cmd_rand(char *args) {
    int depth = 0; bool quiet = false;
    if (!parse_search_args(args, true, depth, quiet)) {
        detsim::ui::ui_printf("Usage: rand <depth> [--quiet]\n");
        return 1;
    }
    SearchDisplayScope display(quiet);
    return exec_rand(depth);
}

int cmd_guided(char *args) {
    const char *usage = "Usage: guided [depth] [--max-states N] [--quiet]\n";
    int depth = 64;
    size_t max_states = 0;
    bool quiet = false;
    bool got_depth = false;
    std::istringstream input(args ? args : "");
    std::string tok;
    auto parse_u64 = [](const std::string& s, uint64_t& out) {
        auto r = std::from_chars(s.data(), s.data() + s.size(), out);
        return !s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size();
    };
    while (input >> tok) {
        if (tok == "--quiet") {
            quiet = true;
        } else if (tok == "--max-states") {
            std::string val; uint64_t n = 0;
            if (!(input >> val) || !parse_u64(val, n)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            max_states = static_cast<size_t>(n);
        } else if (tok.rfind("--max-states=", 0) == 0) {
            uint64_t n = 0;
            if (!parse_u64(tok.substr(13), n)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            max_states = static_cast<size_t>(n);
        } else if (!got_depth) {
            uint64_t n = 0;
            if (!parse_u64(tok, n) || n == 0 || n > INT32_MAX) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            depth = static_cast<int>(n);
            got_depth = true;
        } else {
            detsim::ui::ui_printf("%s", usage);
            return 1;
        }
    }
    SearchDisplayScope display(quiet);
    return exec_guided(depth, max_states);
}

int cmd_pct(char *args) {
    const char *usage = "Usage: pct <depth> <bug_depth> [runs] [--seed S] [--quiet]\n";
    int depth = 0, bug_depth = 0, runs = 10;
    uint64_t seed = 1;
    bool quiet = false;
    std::vector<uint64_t> pos;
    std::istringstream input(args ? args : "");
    std::string tok;
    auto parse_u64 = [](const std::string& s, uint64_t& out) {
        auto r = std::from_chars(s.data(), s.data() + s.size(), out);
        return !s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size();
    };
    while (input >> tok) {
        if (tok == "--quiet") {
            quiet = true;
        } else if (tok == "--seed") {
            std::string val;
            if (!(input >> val) || !parse_u64(val, seed)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
        } else if (tok.rfind("--seed=", 0) == 0) {
            if (!parse_u64(tok.substr(7), seed)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
        } else {
            uint64_t n = 0;
            if (!parse_u64(tok, n) || n == 0 || n > INT32_MAX) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            pos.push_back(n);
        }
    }
    if (pos.size() < 2 || pos.size() > 3) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    depth = static_cast<int>(pos[0]);
    bug_depth = static_cast<int>(pos[1]);
    if (pos.size() == 3)
        runs = static_cast<int>(pos[2]);
    SearchDisplayScope display(quiet);
    return exec_pct(depth, bug_depth, runs, seed);
}

int cmd_hybrid(char *args) {
    const char *usage = "Usage: hybrid <walk_depth> <bug_depth> <walks> <bfs_depth> [--max-waypoints W] [--seed S] [--quiet]\n";
    size_t max_waypoints = 16;
    uint64_t seed = 1;
    bool quiet = false;
    std::vector<uint64_t> pos;
    std::istringstream input(args ? args : "");
    std::string tok;
    auto parse_u64 = [](const std::string& s, uint64_t& out) {
        auto r = std::from_chars(s.data(), s.data() + s.size(), out);
        return !s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size();
    };
    while (input >> tok) {
        if (tok == "--quiet") {
            quiet = true;
        } else if (tok == "--max-waypoints") {
            std::string val; uint64_t n = 0;
            if (!(input >> val) || !parse_u64(val, n) || n == 0) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            max_waypoints = static_cast<size_t>(n);
        } else if (tok.rfind("--max-waypoints=", 0) == 0) {
            uint64_t n = 0;
            if (!parse_u64(tok.substr(16), n) || n == 0) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            max_waypoints = static_cast<size_t>(n);
        } else if (tok == "--seed") {
            std::string val;
            if (!(input >> val) || !parse_u64(val, seed)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
        } else if (tok.rfind("--seed=", 0) == 0) {
            if (!parse_u64(tok.substr(7), seed)) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
        } else {
            uint64_t n = 0;
            if (!parse_u64(tok, n) || n > INT32_MAX) {
                detsim::ui::ui_printf("%s", usage);
                return 1;
            }
            pos.push_back(n);
        }
    }
    if (pos.size() != 4 || pos[0] == 0 || pos[1] == 0 || pos[2] == 0) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    SearchDisplayScope display(quiet);
    return exec_hybrid(static_cast<int>(pos[0]), static_cast<int>(pos[1]),
                       static_cast<int>(pos[2]), static_cast<int>(pos[3]),
                       max_waypoints, seed);
}

int cmd_net(char *args) {
    const char *usage = "Usage: net <isolate|heal> <node> | net status\n";
    std::istringstream input(args ? args : "");
    std::string sub;
    if (!(input >> sub)) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    if (sub == "status") {
        for (int i = 0; i < NP; ++i) {
            detsim::ui::ui_printf("Node %d drop_mask=0x%llx\n", i,
                                  (unsigned long long)ptmc_state.running_state.net_drop_mask[i]);
        }
        return 0;
    }
    if (sub != "isolate" && sub != "heal") {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    std::string node_str;
    if (!(input >> node_str)) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    int node = -1;
    const auto r = std::from_chars(node_str.data(), node_str.data() + node_str.size(), node);
    if (r.ec != std::errc{} || r.ptr != node_str.data() + node_str.size() ||
        node < 0 || node >= NP) {
        detsim::ui::ui_printf("Invalid node index (expected 0..%d)\n", NP - 1);
        return 1;
    }
    ptmc_state.cursor = node;
    const int rc = load_exec_store(sub == "isolate" ? TransitionAction::NetIsolate
                                                    : TransitionAction::NetHeal);
    if (rc < 0) {
        detsim::ui::ui_printf("net %s %d failed\n", sub.c_str(), node);
        return 1;
    }
    detsim::ui::ui_printf("Network %s applied to node %d\n", sub.c_str(), node);
    return 0;
}

int cmd_crash(char *args) {
    const char *usage = "Usage: crash <node> [clean|powerloss]\n";
    std::istringstream input(args ? args : "");
    std::string node_str, mode_str;
    if (!(input >> node_str)) {
        detsim::ui::ui_printf("%s", usage);
        return 1;
    }
    int node = -1;
    const auto r = std::from_chars(node_str.data(), node_str.data() + node_str.size(), node);
    if (r.ec != std::errc{} || r.ptr != node_str.data() + node_str.size() ||
        node < 0 || node >= NP) {
        detsim::ui::ui_printf("Invalid node index (expected 0..%d)\n", NP - 1);
        return 1;
    }
    bool power_loss = false;
    if (input >> mode_str) {
        if (mode_str == "clean") power_loss = false;
        else if (mode_str == "powerloss") power_loss = true;
        else { detsim::ui::ui_printf("%s", usage); return 1; }
        std::string extra;
        if (input >> extra) { detsim::ui::ui_printf("%s", usage); return 1; }
    }
    ptmc_state.cursor = node;
    const int rc = load_exec_store(power_loss ? TransitionAction::CrashPowerLoss
                                              : TransitionAction::CrashClean);
    return rc < 0 ? 1 : 0;
}

/* ======================================================================
 * Expression and Debug Commands
 * ====================================================================== */

int cmd_p(char *args) {
    if (!args || (args[0] == 0)) {
        detsim::ui::ui_printf("Give an expression\n");
        return 1;
    }
    expr_print(args);
    return 0;
}

int cmd_bt(char *args) {
    int tracee = ptmc_state.cursor;
    if (tracee < 0 || tracee >= NP) {
        detsim::ui::ui_printf("No process selected\n");
        return 0;
    }
    int pid = ptmc_state.pids[tracee];
    if (args != NULL && *args != '\0') {
        /* bt [slot]: unwind the selected *thread*, not just the main task.
         * A warm-start boundary is often reached by a worker thread; without
         * this the stack of the wrong task would be compared. */
        const char *end = nullptr;
        long slot = std::strtol(args, const_cast<char **>(&end), 10);
        const auto &threads = ptmc_state.running_state.child[tracee].threads;
        if (end == args || *end != '\0' || slot < 0 || slot >= (long)threads.size()) {
            detsim::ui::ui_printf("Invalid thread index %s (must be 0-%zu)\n",
                                  args, threads.empty() ? 0 : threads.size() - 1);
            return 0;
        }
        if (threads[slot].physical_tid > 0)
            pid = threads[slot].physical_tid;
    }
    dwarf_print_stack_trace(pid);
    return 0;
}

int cmd_frame(char *args) {
    if (!args) {
        detsim::ui::ui_printf("Current frame: %d\n", dwarf_get_current_frame());
        return 0;
    }
    int frame = atoi(args);
    if (dwarf_set_frame(frame)) {
        detsim::ui::ui_printf("Switched to frame %d\n", frame);
    } else {
        detsim::ui::ui_printf("Invalid frame %d\n", frame);
    }
    return 0;
}

int cmd_locals(char *args) {
    (void)args;
    int pid = ptmc_state.pids[ptmc_state.cursor];
    dwarf_print_local_vars(pid);
    return 0;
}

/* ======================================================================
 * Memory Commands
 * ====================================================================== */

int cmd_x(char *args) {
    if (!args) {
        detsim::ui::ui_printf("Usage: x/[count][format][size] <addr>\n");
        return 0;
    }

    int count = 4;
    char format = 'x';
    int size = 1;
    uint64_t addr = 0;

    if (args[0] == '/') {
        args++;
        if (isdigit(args[0])) {
            count = atoi(args);
            while (isdigit(*args)) args++;
        }
        if (*args && strchr("xd uotcsi", *args)) {
            format = *args;
            args++;
        }
        if (*args) {
            switch (*args) {
                case 'b': size = 1; break;
                case 'h': size = 2; break;
                case 'w': size = 4; break;
                case 'g': size = 8; break;
            }
            args++;
        }
        while (*args && isspace(*args)) args++;
    }

    addr = strtoul(args, NULL, 0);
    int pid = ptmc_state.pids[ptmc_state.cursor];

    detsim::ui::ui_printf("Memory at 0x%lx:\n", addr);

    for (int i = 0; i < count; i++) {
        if (i % 4 == 0) {
            if (i > 0) detsim::ui::ui_printf("\n");
            detsim::ui::ui_printf("  0x%016lx: ", addr + i * size);
        }

        uint64_t val = 0;
        switch (size) {
            case 1: val = tracee_read_byte(pid, (void *)(addr + i)); break;
            case 2: val = tracee_read_word(pid, (void *)(addr + i * 2)) & 0xFFFF; break;
            case 4: val = tracee_read_word(pid, (void *)(addr + i * 4)) & 0xFFFFFFFF; break;
            case 8: val = tracee_read_word(pid, (void *)(addr + i * 8)); break;
        }

        switch (format) {
            case 'x': detsim::ui::ui_printf("%0*lx ", size * 2, val); break;
            case 'd': detsim::ui::ui_printf("%*ld ", size * 3, (int64_t)val); break;
            case 'u': detsim::ui::ui_printf("%*lu ", size * 3, val); break;
            case 'o': detsim::ui::ui_printf("%0*lo ", size * 3, val); break;
            default:  detsim::ui::ui_printf("%0*lx ", size * 2, val); break;
        }
    }
    detsim::ui::ui_printf("\n");
    return 0;
}

/* ======================================================================
 * Info and State Commands
 * ====================================================================== */

static std::string format_addr_short(const struct sockaddr_in &addr) {
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
    char buf[64];
    snprintf(buf, sizeof(buf), "%s:%d", ip, ntohs(addr.sin_port));
    return std::string(buf);
}

int cmd_info(char *args) {
    if (args && strcmp(args, "current") == 0) {
        show_syscall_current();
        return 0;
    }
    if (args && (strcmp(args, "sock") == 0 || strcmp(args, "socket") == 0)) {
        detsim::ui::ui_printf("[Socket States]\n");
        for (int i = 0; i < NP; i++) {
            const auto &sockets = ptmc_state.sock_states[i].sockets();
            if (!sockets.empty()) {
                detsim::ui::ui_printf("Process %d:\n", i);
                for (const auto &kv : sockets) {
                    const Socket &sock = kv.second;
                    detsim::ui::ui_printf("  fd=%d: type=%d\n", sock.fd, sock.type);
                }
            }
        }
        return 0;
    }

    detsim::ui::ui_printf("Current process: %d (pid=%d)\n",
                          ptmc_state.cursor, ptmc_state.pids[ptmc_state.cursor]);
    show_syscall_history();
    return 0;
}

int cmd_diff(char *args) {
    std::istringstream input(args ? args : "");
    std::string token;
    std::vector<std::string> prefixes;
    JsonDiffOptions options;
    bool memory_only = false;

    while (input >> token) {
        if (token == "-b" || token == "--brief") {
            options.brief = true;
        } else if (token == "-m" || token == "--memory-only") {
            memory_only = true;
        } else if (token.rfind("--max-diff=", 0) == 0) {
            const std::string value = token.substr(11);
            size_t parsed = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
                parsed == 0 || parsed > 10000) {
                detsim::ui::ui_printf("Usage: diff [--brief] [--max-diff=N] HASH1 HASH2\n");
                return 0;
            }
            options.max = parsed;
        } else if (!token.empty() && token[0] == '-') {
            detsim::ui::ui_printf("Usage: diff [--brief] [--max-diff=N] HASH1 HASH2\n");
            return 0;
        } else {
            prefixes.push_back(token);
        }
    }

    if (memory_only) {
        detsim::ui::ui_printf(
            "diff: memory-only comparison is unavailable; this command compares saved StateView JSON\n");
        return 0;
    }
    if (prefixes.size() != 2) {
        detsim::ui::ui_printf("Usage: diff [--brief] [--max-diff=N] HASH1 HASH2\n");
        return 0;
    }

    hash_type hashes[2] = {};
    for (int i = 0; i < 2; ++i) {
        auto matches = SysStateStore::instance().find_by_prefix(prefixes[i]);
        if (matches.size() == 1) {
            hashes[i] = matches[0];
        } else if (matches.empty()) {
            detsim::ui::ui_printf("No state found with prefix '%s'\n", prefixes[i].c_str());
            return 0;
        } else {
            detsim::ui::ui_printf("Multiple states match prefix '%s':\n", prefixes[i].c_str());
            for (size_t j = 0; j < matches.size() && j < 10; ++j)
                detsim::ui::ui_printf("  %016lx\n", matches[j]);
            if (matches.size() > 10)
                detsim::ui::ui_printf("  ... and %zu more\n", matches.size() - 10);
            return 0;
        }
    }

    detsim::ui::ui_printf("=== State diff: %016lx vs %016lx ===\n", hashes[0], hashes[1]);
    try {
        sys_state left(hashes[0]);
        sys_state right(hashes[1]);
        for (int process = 0; process < NP; ++process) {
            if (options.count >= options.max) break;
            detsim::StateView left_view(left);
            detsim::StateView right_view(right);
            const auto left_json = nlohmann::json::parse(left_view.inspect_json(process));
            const auto right_json = nlohmann::json::parse(right_view.inspect_json(process));
            const size_t before = options.count;
            json_diff(left_json, right_json, "process" + std::to_string(process), options);
            if (options.count > before)
                detsim::ui::ui_printf("  (process %d)\n", process);
        }
    } catch (const std::exception &error) {
        detsim::ui::ui_printf("diff unavailable: %s\n", error.what());
        return 0;
    }

    if (options.count == 0)
        detsim::ui::ui_printf("No StateView differences.\n");
    else
        detsim::ui::ui_printf("Differences: %zu%s\n", options.count,
                              options.count >= options.max ? " (limit reached)" : "");
    return 0;
}

/* ======================================================================
 * Filesystem Commands
 * ====================================================================== */

int cmd_ls(char *args) {
    (void)args;
    int tracee_idx = ptmc_state.cursor;
    auto &fs = ptmc_state.fs_states[tracee_idx];

    detsim::ui::ui_printf("Files in VFS for process %d:\n", tracee_idx);
    for (const auto &kv : fs.filesystem) {
        detsim::ui::ui_printf("  %s\n", kv.first.c_str());
    }
    return 0;
}

int cmd_stat(char *args) {
    (void)args;
    detsim::ui::ui_printf("stat: not yet implemented\n");
    return 0;
}

int cmd_hexdump(char *args) {
    (void)args;
    detsim::ui::ui_printf("hexdump: not yet implemented\n");
    return 0;
}

/* ======================================================================
 * Batch Commands
 * ====================================================================== */

int cmd_batch(char *args) {
    static int in_call = 0;
    if (in_call) {
        detsim::ui::ui_printf("cmd_batch is not designed for nested invoke\n");
        return 1;
    }
    in_call = 1;
    g_in_batch_mode = true;
    struct BatchGuard {
        int &flag;
        ~BatchGuard() { flag = 0; g_in_batch_mode = false; }
    } guard{in_call};

    if (args == NULL) {
        detsim::ui::ui_printf("Usage: batch <filename>\n");
        in_call = 0;
        return 1;
    }

    FILE *fp = fopen(args, "r");
    if (!fp) {
        detsim::ui::ui_printf("Cannot open file: %s\n", args);
        in_call = 0;
        return 1;
    }

    char line[1024];
    int cmd_count = 0;

    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n')
            line[len - 1] = '\0';

        char *p = line;
        while (*p && isspace(*p)) p++;
        if (*p == '\0' || *p == '#') continue;

        int ret = execute_command_line(p);
        cmd_count++;

        if (ret < 0) break;
    }

    fclose(fp);
    in_call = 0;

    detsim::ui::ui_printf("Batch executed %d commands from %s\n", cmd_count, args);
    return 0;
}
