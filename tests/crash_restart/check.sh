#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
tracer="$root/tracer"

make -C "$root" NP=2 >/dev/null
make -C "$here" >/dev/null

cmds="$here/.check-cmds.txt"
cfg="$here/.check-cfg.json"
log="$here/.check-run.log"
cleanup() {
    rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-* "$cmds" "$cfg" "$log"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

make_manual_cfg() {
    local spawn=$1
    cat > "$cfg" <<EOF
{
  "Loglevel": 0,
  "Nodes": 2,
  "Tracee": [["./test", "0", "$spawn"], ["./test", "1"]],
  "Addr": ["192.168.0.1", "192.168.0.2"],
  "WorkingDir": "/",
  "FSMap": [],
  "CrashRestart": {
    "enabled": true,
    "clean": true,
    "power_loss": true,
    "nodes": [0],
    "max_crashes": 1,
    "restart_delay_ms": 100
  },
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
}

write_manual_cmds() {
    local mode=$1
    local extra_n0=$2
    {
        echo "sw 1"
        for _ in $(seq 1 35); do echo "si"; done
        echo "sw 0"
        for _ in $(seq 1 "$extra_n0"); do echo "si"; done
        echo "crash 0 $mode"
        echo "sw 1"
        for _ in $(seq 1 10); do echo "si"; done
        echo "p saw_eof"
        echo "p got_ack"
        echo "sw 0"
        for _ in $(seq 1 40); do echo "si"; done
        echo "p sync_ok"
        echo "p nosync_present"
        echo "p restarted"
        echo "q"
    } > "$cmds"
}

check_val() {
    local label=$1 name=$2 want=$3
    local got
    got=$(grep -E "^${name} = -?[0-9]+$" "$log" | tail -1 | sed -E "s/^${name} = //" || true)
    [ "$got" = "$want" ] || fail "$label: $name expected '$want', got '${got:-<missing>}'"
}

# 1. Manual clean crash: node 1 sees EOF, restarted node 0 keeps BOTH sync.dat and nosync.dat.
make_manual_cfg 0
write_manual_cmds clean 55
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 || {
    tail -30 "$log" >&2
    fail "manual clean crash exited non-zero"
}
check_val "clean crash" got_ack 1
check_val "clean crash" saw_eof 1
check_val "clean crash" sync_ok 1
check_val "clean crash" nosync_present 1
check_val "clean crash" restarted 1
echo "PASS: manual clean crash (EOF observed, both sync.dat & nosync.dat preserved)"

# 2. Manual power-loss crash: node 1 sees EOF, restarted node 0 keeps sync.dat and LOSES nosync.dat.
make_manual_cfg 0
write_manual_cmds powerloss 55
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 || {
    tail -30 "$log" >&2
    fail "manual powerloss crash exited non-zero"
}
check_val "powerloss crash" got_ack 1
check_val "powerloss crash" saw_eof 1
check_val "powerloss crash" sync_ok 1
check_val "powerloss crash" nosync_present 0
check_val "powerloss crash" restarted 1
echo "PASS: manual powerloss crash (EOF observed, sync.dat kept, nosync.dat dropped)"

# 3. Multithreaded node 0 power-loss crash: cleanly parks extra carrier and restarts single main thread.
make_manual_cfg 1
write_manual_cmds powerloss 80
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 || {
    tail -30 "$log" >&2
    fail "multithreaded powerloss crash exited non-zero"
}
if grep -qE "DetSim state/execution error|Unsupported snapshot restore across thread" "$log"; then
    grep -E "DetSim state/execution error|Unsupported snapshot restore across thread" "$log" | head -3 >&2
    fail "multithreaded powerloss crash hit tracer error"
fi
check_val "MT powerloss crash" sync_ok 1
check_val "MT powerloss crash" nosync_present 0
check_val "MT powerloss crash" restarted 1
echo "PASS: multithreaded node 0 powerloss crash (carrier parked, single-thread restart clean)"

# 4. Automated guided search discovers the power-loss crash-consistency violation.
printf 'guided 40 --max-states 2000\nq\n' > "$cmds"
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$here/cfg_crash.json") >"$log" 2>&1 || {
    tail -30 "$log" >&2
    fail "automated crash search exited non-zero"
}
line=$(grep -E '^GUIDED_RESULT ' "$log" | tail -1 || true)
[ -n "$line" ] || fail "missing GUIDED_RESULT"
echo "$line" | grep -q '"violation":true' || {
    tail -20 "$log" >&2
    fail "automated crash search missed power-loss violation: $line"
}
echo "PASS: automated crash search discovered power-loss violation ($line)"

echo
echo "PASS: all crash_restart checks succeeded"
