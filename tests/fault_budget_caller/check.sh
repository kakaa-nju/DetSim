#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
tracer="$root/tracer"

make -C "$root" NP=1 >/dev/null
make -C "$here" >/dev/null

cmds="$here/.check-cmds.txt"
cfg="$here/.check-cfg.json"
log="$here/.check-run.log"
trap 'rm -rf "$here/memory" "$here/sstate" "$cmds" "$cfg" "$log"' EXIT

printf 'bfs\nq\n' > "$cmds"

fail() { echo "FAIL: $*" >&2; exit 1; }

run_bfs() {
    local label=$1
    local cfg_file=$2
    local expect=$3 # "pass" or "violation"
    rm -rf "$here/memory" "$here/sstate"
    # Explicitly unset DETSIM_SNAPSHOT_BACKEND so default=pages is exercised.
    (cd "$here" && env -u DETSIM_SNAPSHOT_BACKEND timeout 120 "$tracer" -n -b "$cmds" -c "$cfg_file") >"$log" 2>&1 ||
        fail "$label: tracer exited non-zero"
    if grep -qE "DetSim state/execution error|ChoosePoint caller symbol not found|Invalid DETSIM_SNAPSHOT_BACKEND" "$log"; then
        grep -E "DetSim state/execution error|ChoosePoint caller symbol not found|Invalid DETSIM_SNAPSHOT_BACKEND" "$log" | head -3 >&2
        fail "$label: unexpected tracer error"
    fi
    local has_violation=0
    if grep -qE 'Assertion ".*" fail at sys_state' "$log"; then
        has_violation=1
    fi
    if [ "$expect" = "pass" ] && [ "$has_violation" -ne 0 ]; then
        grep -E 'Assertion ".*" fail at sys_state' "$log" | head -3 >&2
        fail "$label: unexpected assertion violation"
    fi
    if [ "$expect" = "violation" ] && [ "$has_violation" -eq 0 ]; then
        fail "$label: expected assertion violation, but none occurred"
    fi
    echo "PASS: $label"
}

# 1. Caller-PC filter (fast rbp walk): ignored_err is never EIO, target_err CAN be EIO.
run_bfs "caller filter (ignored_err == 0 holds)" "$here/cfg_caller.json" pass

cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2, "callers": ["helper_target"]}],
  "ChooseFunc": "./choose.so",
  "Assertions": ["target_err != 5"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
run_bfs "caller filter (target_err == EIO reachable)" "$cfg" violation

# 2. Caller-PC filter with -fomit-frame-pointer (libunwind fallback).
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test_omitfp"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2, "callers": ["helper_target"]}],
  "ChooseFunc": "./choose.so",
  "Assertions": ["ignored_err == 0"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
run_bfs "caller filter omit-fp (ignored_err == 0 holds)" "$cfg" pass

cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test_omitfp"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2, "callers": ["helper_target"]}],
  "ChooseFunc": "./choose.so",
  "Assertions": ["target_err != 5"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
run_bfs "caller filter omit-fp (target_err == EIO reachable)" "$cfg" violation

# 3. Unknown caller symbol fails closed.
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2, "callers": ["no_such_symbol_xyz"]}],
  "ChooseFunc": "./choose.so",
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
rm -rf "$here/memory" "$here/sstate"
if (cd "$here" && env -u DETSIM_SNAPSHOT_BACKEND timeout 60 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1; then
    fail "unknown caller symbol should fail closed"
fi
grep -q "ChoosePoint caller symbol not found: no_such_symbol_xyz" "$log" ||
    fail "unknown caller symbol did not report expected error"
echo "PASS: unknown caller symbol fails closed"

# 4. FaultBudget = 1: faults_seen <= 1 always holds, faults_seen == 1 IS reachable.
run_bfs "fault budget 1 (faults_seen <= 1 holds)" "$here/cfg_budget.json" pass

cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2}],
  "ChooseFunc": "./choose.so",
  "FaultBudget": 1,
  "Assertions": ["faults_seen == 0"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
run_bfs "fault budget 1 (faults_seen == 1 reachable)" "$cfg" violation

# 5. Control: unlimited FaultBudget (-1) DOES reach faults_seen > 1.
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./test"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "read", "choose": 2}],
  "ChooseFunc": "./choose.so",
  "FaultBudget": -1,
  "Assertions": ["faults_seen <= 1"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
run_bfs "fault budget -1 control (faults_seen > 1 reachable)" "$cfg" violation

# 6. Verify DETSIM_FAULT_BUDGET env override works and default backend is pages.
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && env -u DETSIM_SNAPSHOT_BACKEND DETSIM_FAULT_BUDGET=1 timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 ||
    fail "env override DETSIM_FAULT_BUDGET=1: tracer exited non-zero"
if grep -qE 'Assertion ".*" fail at sys_state' "$log"; then
    fail "env override DETSIM_FAULT_BUDGET=1: unexpected violation"
fi
echo "PASS: env override DETSIM_FAULT_BUDGET=1"

# 7. Verify default snapshot backend is pages (DFS emits PAGE_CAPTURE only when
#    page_capture_enabled() is true) and DETSIM_SNAPSHOT_BACKEND=full disables it.
dfs_cmds="$here/.check-dfs-cmds.txt"
printf 'dfs 64\nq\n' > "$dfs_cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && env -u DETSIM_SNAPSHOT_BACKEND timeout 120 "$tracer" -n -b "$dfs_cmds" -c "$here/cfg_budget.json") >"$log" 2>&1 ||
    fail "default pages backend check: tracer exited non-zero"
grep -qE '^PAGE_CAPTURE ' "$log" || fail "default pages backend did not emit PAGE_CAPTURE stats"
grep -qE '"captures":[1-9][0-9]*' "$log" || fail "default pages backend recorded 0 captures"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && DETSIM_SNAPSHOT_BACKEND=full timeout 120 "$tracer" -n -b "$dfs_cmds" -c "$here/cfg_budget.json") >"$log" 2>&1 ||
    fail "full backend check: tracer exited non-zero"
if grep -qE '^PAGE_CAPTURE ' "$log"; then
    fail "DETSIM_SNAPSHOT_BACKEND=full unexpectedly emitted PAGE_CAPTURE stats"
fi
rm -f "$dfs_cmds"
echo "PASS: default snapshot backend is pages (and full disables it)"

echo
echo "PASS: all fault_budget_caller checks succeeded"
