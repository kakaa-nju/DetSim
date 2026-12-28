#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
tracer="$root/tracer"

make -C "$root" NP=2 >/dev/null
make -C "$here" >/dev/null

cmds="$here/.check-cmds.txt"
cfg="$here/.check-cfg.json"
log_none="$here/.check-none.log"
log_por="$here/.check-por.log"
log_env="$here/.check-env.log"
log_bug="$here/.check-bug.log"
log_par="$here/.check-par.log"
cleanup() {
    rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-* \
           "$cmds" "$cfg" "$log_none" "$log_por" "$log_env" "$log_bug" "$log_par"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

extract_transitions() {
    local logfile=$1
    local val
    val=$(grep -E '^SEARCH_WORK ' "$logfile" | tail -1 | sed -nE 's/.*"transitions":([0-9]+).*/\1/p')
    [ -n "$val" ] || fail "missing SEARCH_WORK transitions in $logfile"
    echo "$val"
}

# 1. Baseline BFS (all reductions OFF).
cleanup
printf 'bfs\nq\n' > "$cmds"
(cd "$here" && timeout 180 "$tracer" -n -b "$cmds" -c "$here/cfg_none.json") >"$log_none" 2>&1 ||
    fail "baseline BFS exited non-zero"
grep -qE '^SEARCH_EXITED ' "$log_none" || fail "baseline BFS did not reach exit state"
grep -qE 'Assertion ".*" fail at sys_state' "$log_none" && fail "baseline BFS hit unexpected violation"
t_none=$(extract_transitions "$log_none")
echo "INFO: baseline transitions = $t_none"

# 2. Reduced BFS (POR + macro-step + symmetry).
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 180 "$tracer" -n -b "$cmds" -c "$here/cfg_por.json") >"$log_por" 2>&1 ||
    fail "POR BFS exited non-zero"
grep -qE '^SEARCH_EXITED ' "$log_por" || fail "POR BFS did not reach exit state"
grep -qE 'Assertion ".*" fail at sys_state' "$log_por" && fail "POR BFS hit unexpected violation"
grep -qE '^SEARCH_POR ' "$log_por" || fail "POR BFS did not emit SEARCH_POR summary"
t_por=$(extract_transitions "$log_por")
echo "INFO: POR+macro+sym transitions = $t_por"

if [ $((t_por * 5)) -gt "$t_none" ]; then
    fail "expected >= 5x transition reduction, got baseline=$t_none vs por=$t_por"
fi
echo "PASS: transition reduction >= 5x ($t_none -> $t_por)"

# 3. Env overrides produce the same reduction on cfg_none.json.
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && DETSIM_POR=ample DETSIM_MACRO_STEP=1 DETSIM_SYMMETRY=1 \
    timeout 180 "$tracer" -n -b "$cmds" -c "$here/cfg_none.json") >"$log_env" 2>&1 ||
    fail "env-override POR BFS exited non-zero"
grep -qE '^SEARCH_EXITED ' "$log_env" || fail "env-override POR BFS did not reach exit state"
t_env=$(extract_transitions "$log_env")
[ "$t_env" = "$t_por" ] || fail "env-override transitions ($t_env) != JSON transitions ($t_por)"
echo "PASS: env overrides match JSON config ($t_env transitions)"

# 4. Bug-finding equivalence: assertion that fails after UDP delivery triggers
#    in BOTH baseline and POR+macro+sym.
cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 2,
  "Tracee": [["./test", "0"], ["./test", "1"]],
  "Addr": ["192.168.0.1", "192.168.0.2"],
  "WorkingDir": "/",
  "FSMap": [],
  "Assertions": ["tracee1(got_msg == 0)"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 180 "$tracer" -n -b "$cmds" -c "$cfg") >"$log_bug" 2>&1 ||
    fail "baseline bug check exited non-zero"
grep -qE 'Assertion ".*" fail at sys_state' "$log_bug" ||
    fail "baseline bug check missed expected violation"

cat > "$cfg" <<'EOF'
{
  "Loglevel": 0,
  "Nodes": 2,
  "Tracee": [["./test", "0"], ["./test", "1"]],
  "Addr": ["192.168.0.1", "192.168.0.2"],
  "WorkingDir": "/",
  "FSMap": [],
  "Assertions": ["tracee1(got_msg == 0)"],
  "Search": {
    "por": "ample",
    "macro_step": true,
    "macro_step_limit": 64,
    "symmetry": true
  },
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 180 "$tracer" -n -b "$cmds" -c "$cfg") >"$log_bug" 2>&1 ||
    fail "POR bug check exited non-zero"
grep -qE 'Assertion ".*" fail at sys_state' "$log_bug" ||
    fail "POR bug check missed expected violation"
echo "PASS: bug-finding equivalence (violation caught in both baseline and POR)"

# 5. Parallel BFS with POR+macro+sym completes cleanly.
printf 'parallel 2 20 --strategy bfs\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-*
(cd "$here" && timeout 180 "$tracer" -n -b "$cmds" -c "$here/cfg_por.json") >"$log_par" 2>&1 ||
    fail "parallel POR BFS exited non-zero"
if grep -qE "Incomplete worker actor expansion|DetSim state/execution error" "$log_par"; then
    grep -E "Incomplete worker actor expansion|DetSim state/execution error" "$log_par" | head -3 >&2
    fail "parallel POR BFS hit worker error"
fi
grep -qE '"status":"complete"' "$log_par" || {
    tail -15 "$log_par" >&2
    fail "parallel POR BFS did not report status=complete"
}
echo "PASS: parallel 2 20 --strategy bfs with POR+macro+sym completed"

echo
echo "PASS: all por_reduction checks succeeded"
