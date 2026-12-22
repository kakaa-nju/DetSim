#!/bin/bash
# Filesystem choose-point regression.
#
# One tracee performs openat/write/lseek/read/fstat/newfstatat/access/close/
# unlink/mkdir/unlinkat and records the visible result of each call.  Each run
# configures exactly one ChoosePoint (2 outcomes) and drives every step with
# the same `si <choice>`: non-choice syscalls ignore the preset, so it waits
# for the one branchable call.
#
#   choice 0  -> choose.cpp returns nullptr: DetSim's default model
#   choice 1  -> the handler replaces the whole result.  A failing branch must
#                not change offsets, file contents or namespace state; a
#                stat-family branch writes its synthesized struct through the
#                syscall's own result argument.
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
  "Tracee": [["./fs_choice", "0"]],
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
        for _ in $(seq 1 26); do echo "si $1"; done
        for name in g_write_ret g_errno g_pos g_lseek_ret g_read_ret g_buf_first \
                    g_fstat_ret g_fstat_size g_fstat_mode g_stat_ret g_stat_size \
                    g_stat_mode g_access_ret g_close_ret g_unlink_ret g_reopen_ret \
                    g_mkdir_ret g_unlinkat_ret g_dir_exists; do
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
        want=${want//%/ }
        got=$(grep -E "^${name} = -?[0-9]+$" "$log" | tail -1 | sed -E "s/^${name} = //" || true)
        [ "$got" = "$want" ] || fail "$label: $name expected '$want', got '${got:-<missing>}'"
    done
    echo "PASS: $label ($syscall choice $choice)"
}

# ---- choice 0: no handler outcome; the default filesystem model runs ----
run_case "default write" write 0 \
    g_write_ret=5 g_errno=0 g_pos=5 g_lseek_ret=0 g_read_ret=5 g_buf_first=104 \
    g_fstat_ret=0 g_fstat_size=5 g_fstat_mode=384 g_stat_ret=0 g_stat_size=5 \
    g_stat_mode=384 g_access_ret=0 g_close_ret=0 g_unlink_ret=0 g_reopen_ret=-1 \
    g_mkdir_ret=0 g_unlinkat_ret=0 g_dir_exists=0

# ---- choice 1: each handler replaces the result / output buffer ----
run_case "ENOSPC on write" write 1 \
    g_write_ret=-1 g_errno=28 g_pos=0 g_read_ret=0 g_buf_first=0 \
    g_fstat_size=0 g_stat_size=0 g_close_ret=0 g_unlink_ret=0
run_case "EIO on read" read 1 \
    g_read_ret=-1 g_buf_first=0 g_pos=5 g_fstat_size=5 g_stat_size=5
run_case "synthetic lseek result" lseek 1 \
    g_pos=4242 g_lseek_ret=4242 g_read_ret=0 g_buf_first=0 g_fstat_size=5
run_case "synthesized fstat buffer" fstat 1 \
    g_fstat_ret=0 g_fstat_size=777 g_fstat_mode=420 g_stat_size=5 g_stat_mode=384
run_case "synthesized newfstatat buffer" newfstatat 1 \
    g_stat_ret=0 g_stat_size=888 g_stat_mode=416 g_fstat_size=5 g_fstat_mode=384
run_case "EACCES on access" access 1 g_access_ret=-1
run_case "EIO on close" close 1 \
    g_close_ret=-1 g_unlink_ret=-2000 g_reopen_ret=-2000 g_mkdir_ret=0 g_unlinkat_ret=0
run_case "EBUSY on unlink" unlink 1 \
    g_unlink_ret=-1 g_reopen_ret=3 g_mkdir_ret=0 g_unlinkat_ret=0 g_dir_exists=0
run_case "EBUSY on unlinkat(AT_REMOVEDIR)" unlinkat 1 \
    g_unlink_ret=0 g_unlinkat_ret=-1 g_dir_exists=1 g_mkdir_ret=0

echo
echo "PASS: filesystem choose points materialize failures and output buffers"
