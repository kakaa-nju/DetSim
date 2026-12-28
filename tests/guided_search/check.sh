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
cleanup() {
    rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-* "$cmds" "$cfg" "$log"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

# 1. guided with custom abstract_state() hook
printf 'guided 30 --max-states 2000\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg.json") >"$log" 2>&1 ||
    fail "guided exited non-zero"
line=$(grep -E '^GUIDED_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing GUIDED_RESULT"
echo "$line" | grep -q '"violation":true' || fail "guided missed violation: $line"
uabs=$(echo "$line" | sed -nE 's/.*"unique_abstract":([0-9]+).*/\1/p')
[ -n "$uabs" ] && [ "$uabs" -gt 1 ] || fail "expected unique_abstract > 1: $line"
echo "PASS: guided ($line)"

# 2. pct
printf 'pct 30 3 20 --seed 42\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg.json") >"$log" 2>&1 ||
    fail "pct exited non-zero"
line=$(grep -E '^PCT_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing PCT_RESULT"
echo "$line" | grep -q '"violation":true' || fail "pct missed violation: $line"
echo "PASS: pct ($line)"

# 3. hybrid (Stage A reaches violation directly)
printf 'hybrid 20 3 10 8 --max-waypoints 8 --seed 42\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg.json") >"$log" 2>&1 ||
    fail "hybrid exited non-zero"
line=$(grep -E '^HYBRID_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing HYBRID_RESULT"
echo "$line" | grep -q '"violation":true' || fail "hybrid missed violation: $line"
echo "PASS: hybrid ($line)"

# 3b. hybrid with short Stage A walk so Stage B bounded BFS finds the violation
printf 'hybrid 8 3 5 12 --max-waypoints 8 --seed 42\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg.json") >"$log" 2>&1 ||
    fail "hybrid stage-B exited non-zero"
line=$(grep -E '^HYBRID_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing HYBRID_RESULT (stage B)"
echo "$line" | grep -q '"violation":true' || fail "hybrid stage B missed violation: $line"
sb=$(echo "$line" | sed -nE 's/.*"stage_b_steps":([0-9]+).*/\1/p')
[ -n "$sb" ] && [ "$sb" -gt 0 ] || fail "expected stage_b_steps > 0: $line"
echo "PASS: hybrid stage B ($line)"

# 4. parallel --strategy priority
printf 'parallel 2 20 --strategy priority\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-*
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg.json") >"$log" 2>&1 ||
    fail "parallel priority exited non-zero"
line=$(grep -E '^PARALLEL_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing PARALLEL_RESULT"
echo "$line" | grep -q '"status":"violation"' || fail "parallel priority missed violation: $line"
echo "$line" | grep -q '"strategy":"priority"' || fail "parallel priority wrong strategy: $line"
echo "PASS: parallel priority ($line)"

# 5. built-in fallback abstract_state (no plugin exporting abstract_state())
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
  "Assertions": ["!(phase == 4 && secret == 1)"],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
printf 'guided 30 --max-states 2000\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 ||
    fail "guided fallback exited non-zero"
line=$(grep -E '^GUIDED_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing GUIDED_RESULT (fallback)"
echo "$line" | grep -q '"violation":true' || fail "guided fallback missed violation: $line"
uabs=$(echo "$line" | sed -nE 's/.*"unique_abstract":([0-9]+).*/\1/p')
[ -n "$uabs" ] && [ "$uabs" -ge 1 ] || fail "expected unique_abstract >= 1: $line"
echo "PASS: guided fallback ($line)"

echo
echo "PASS: all guided_search checks succeeded"
