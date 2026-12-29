#!/bin/bash
# System-information and socket choose-point regression.
#
# Each run configures exactly one ChoosePoint (2 outcomes) and drives every
# step with `si <choice>`: non-choice syscalls ignore the preset, so it waits
# for the branchable call.  Choice 0 returns nullptr (default model); choice 1
# replaces the result with synthesized output or an injected errno.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
tracer="$root/tracer"

make -C "$root" NP=1 >/dev/null
make -C "$here" >/dev/null

cfg="$here/.check-config.json"
cmds="$here/.check-cmds.txt"
log="$here/.check-run.log"
trap 'rm -rf "$here/memory" "$here/sstate" "$cfg" "$cmds" "$log"' EXIT

write_config() { # $1 = syscall to branch on
    cat > "$cfg" <<EOF
{
  "Loglevel": 0,
  "Nodes": 1,
  "Tracee": [["./sys_choice", "0"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "ChoosePoint": [{"syscall": "$1", "choose": 2}],
  "ChooseFunc": "./choose.so",
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 11}
}
EOF
}

write_batch() { # $1 = choice
    {
        echo "sw 0"
        for _ in $(seq 1 25); do echo "si $1"; done
        for name in g_uname_ret g_sysname_c g_rlimit_ret g_rlimit_cur g_rlimit_max \
                    g_time_ret g_time_val g_umask_old g_socket_ret g_socket_errno \
                    g_connect_ret g_connect_errno g_clk1_ms g_clk2_ms g_gtod_ms; do
            echo "p $name"
        done
        echo "q"
    } > "$cmds"
}

fail() { echo "FAIL: $*" >&2; exit 1; }

run_case() { # $1 = label, $2 = syscall, $3 = choice, rest = name=value pairs
    label=$1 syscall=$2 choice=$3
    shift 3
    write_config "$syscall"
    write_batch "$choice"
    rm -rf "$here/memory" "$here/sstate"
    (cd "$here" && timeout 120 "$tracer" -n -b "$cmds" -c "$cfg") >"$log" 2>&1 ||
        fail "$label: tracer exited non-zero"
    if grep -qE "DetSim state/execution error|not supported for syscall|requires a ChooseFunc" "$log"; then
        grep -E "DetSim state/execution error|not supported for syscall|requires a ChooseFunc" "$log" | head -2 >&2
        fail "$label: unexpected tracer diagnostic"
    fi
    for pair in "$@"; do
        name=${pair%%=*} want=${pair#*=}
        got=$(grep -E "^${name} = -?[0-9]+$" "$log" | tail -1 | sed -E "s/^${name} = //" || true)
        [ "$got" = "$want" ] || fail "$label: $name expected '$want', got '${got:-<missing>}'"
    done
    echo "PASS: $label ($syscall choice $choice)"
}

run_case "default uname and socket" uname 0 \
    g_uname_ret=0 g_sysname_c=76 g_socket_ret=3 g_socket_errno=0 \
    g_connect_ret=-1 g_connect_errno=111
run_case "synthesized utsname" uname 1 \
    g_uname_ret=0 g_sysname_c=67 g_socket_ret=3 g_connect_errno=111
run_case "synthesized prlimit64 output" prlimit64 1 \
    g_rlimit_ret=0 g_rlimit_cur=555 g_rlimit_max=666
run_case "synthesized time result and output" time 1 \
    g_time_ret=12345 g_time_val=12345
run_case "synthetic umask return" umask 1 \
    g_umask_old=83
run_case "EMFILE on socket" socket 1 \
    g_socket_ret=-1 g_socket_errno=24 g_connect_ret=-1 g_connect_errno=9
run_case "ENETUNREACH on connect" connect 1 \
    g_socket_ret=3 g_connect_ret=-1 g_connect_errno=101
run_case "default clock_gettime and gettimeofday" clock_gettime 0 \
    g_clk1_ms=1000 g_clk2_ms=1000 g_gtod_ms=1000
run_case "monotonic clock_gettime advance persists" clock_gettime 1 \
    g_clk1_ms=1500 g_clk2_ms=1500 g_gtod_ms=1500

echo
echo "PASS: system-info and socket choose points replace results and output buffers"
