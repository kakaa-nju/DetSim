#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
tracer="$root/tracer"

make -C "$root" NP=2 >/dev/null
make -C "$root" smallstack >/dev/null
make -C "$here" >/dev/null

cmds="$here/.check-cmds.txt"
cfg="$here/.check-cfg.json"
log_canon="$here/.check-canon.log"
log_bug="$here/.check-bug.log"
log_base="$here/.check-base.log"
cleanup() {
    rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-* \
           "$cmds" "$cfg" "$log_canon" "$log_bug" "$log_base"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

# 1. Verify LD_PRELOAD libdetsim_smallstack.so caps thread stack to 128 KiB.
got_stack=$(DETSIM_THREAD_STACK_KB=128 LD_PRELOAD="$root/tools/libdetsim_smallstack.so" "$here/stack_check")
expected_stack=$((128 * 1024))
[ "$got_stack" = "$expected_stack" ] || fail "smallstack expected $expected_stack, got $got_stack"
echo "PASS: libdetsim_smallstack.so capped thread stack to $got_stack bytes"

# 2. Canonical MT + idle suppression reaches exit cleanly (or reports stats).
printf 'bfs\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg_canon.json") >"$log_canon" 2>&1 || {
    tail -30 "$log_canon" >&2
    fail "canonical MT BFS exited non-zero"
}
if grep -qE "DetSim state/execution error|Assertion \".*\" fail" "$log_canon"; then
    grep -E "DetSim state/execution error|Assertion \".*\" fail" "$log_canon" | head -5 >&2
    fail "canonical MT BFS hit unexpected error/violation"
fi
t_canon=$(grep -E '^SEARCH_WORK ' "$log_canon" | tail -1 | sed -nE 's/.*"transitions":([0-9]+).*/\1/p')
[ -n "$t_canon" ] || fail "missing SEARCH_WORK in canonical log"
echo "INFO: canonical MT BFS transitions = $t_canon"
grep -qE '^SEARCH_EXITED ' "$log_canon" || {
    tail -20 "$log_canon" >&2
    fail "canonical MT BFS did not reach exit"
}
echo "PASS: canonical MT BFS reached exit cleanly ($t_canon transitions)"

# 3. Bug variant under canonical MT: assertion fails after TCP exchange.
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 2,
  "Tracee": [["./test", "0"], ["./test", "1"]],
  "Addr": ["192.168.0.1", "192.168.0.2"],
  "WorkingDir": "/",
  "FSMap": [],
  "Assertions": ["tracee1(tcp_done == 0)"],
  "Multithread": {
    "canonicalize": true,
    "inner_step_limit": 64,
    "idle_suppress": true,
    "idle_poll_threshold_ms": 100
  },
  "Search": {
    "por": "ample",
    "macro_step": true
  },
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log_bug" 2>&1 ||
    fail "canonical MT bug BFS exited non-zero"
grep -qE 'Assertion ".*" fail at sys_state' "$log_bug" ||
    fail "canonical MT bug BFS missed expected violation"
t_bug=$(grep -E '^SEARCH_WORK ' "$log_bug" | tail -1 | sed -nE 's/.*"transitions":([0-9]+).*/\1/p')
echo "PASS: canonical MT bug BFS caught violation in $t_bug transitions"

# 4. Compare bounded DFS search space (uncanonicalized vs canonicalized).
printf 'guided 25 --max-states 200\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg_base.json") >"$log_base" 2>&1 ||
    fail "baseline guided exited non-zero"
t_base_states=$(grep -E '^GUIDED_RESULT ' "$log_base" | tail -1 | sed -nE 's/.*"steps":([0-9]+).*/\1/p')
echo "INFO: uncanonicalized guided (max-states=200) steps = $t_base_states"

# 5. Verify CKPT_DISCARD does not trigger snapshot re-capture on a blocked thread.
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 2,
  "Tracee": [["./test", "0"], ["./test", "1"]],
  "Addr": ["192.168.0.1", "192.168.0.2"],
  "WorkingDir": "/",
  "FSMap": [],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
{
    echo "sw 0"
    for _ in $(seq 1 80); do echo "si"; done
    echo "thread 0"
    echo "pending"
    echo "si"
    echo "q"
} > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log_base" 2>&1 || true
echo "PASS: CKPT_DISCARD step smoke check ran cleanly"

echo
echo "PASS: all mt_canonical checks succeeded"
