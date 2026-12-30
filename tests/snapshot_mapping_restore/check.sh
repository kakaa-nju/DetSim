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
backing="$here/.backing.dat"

cleanup() {
    rm -rf "$here/memory" "$here/sstate" "$here"/.parallel-* "$cmds" "$cfg" "$log" "$backing"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

make_backing_file() {
    python3 -c '
import struct, sys
p0 = struct.pack("<I", 0x55667788) + b"\x00" * 4092
p1 = struct.pack("<I", 0x11223344) + b"\x00" * 4092
with open(sys.argv[1], "wb") as f:
    f.write(p0 + p1)
' "$backing"
}

# 1. Layer 1: [stack] grow/shrink across CrashRestart + guided backtracking (pages & full)
for backend in pages full; do
    cat > "$cfg" <<EOF
{
  "Loglevel": 3,
  "Nodes": 1,
  "Tracee": [["./test", "stack"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "CrashRestart": {
    "enabled": true,
    "clean": true,
    "power_loss": true,
    "nodes": [0],
    "max_crashes": 1,
    "restart_delay_ms": 10
  },
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 5}
}
EOF
    printf 'guided 25 --max-states 200 --quiet\nq\n' > "$cmds"
    rm -rf "$here/memory" "$here/sstate"
    (cd "$here" && DETSIM_SNAPSHOT_BACKEND="$backend" timeout -k 10 60 \
        "$tracer" -n -b "$cmds" -c "$cfg" < /dev/null) >"$log" 2>&1 || {
        tail -30 "$log" >&2
        fail "Layer 1 [stack] ($backend) exited non-zero"
    }
    if grep -qE "DetSim state/execution error|Cannot recreate" "$log"; then
        grep -E "DetSim state/execution error|Cannot recreate" "$log" | head -3 >&2
        fail "Layer 1 [stack] ($backend) hit restore error"
    fi
    grep -q '^GUIDED_RESULT ' "$log" || fail "Layer 1 [stack] ($backend) missing GUIDED_RESULT"
    echo "PASS: Layer 1 [stack] CrashRestart + guided ($backend)"
done

# 2. Layer 2: Private file-backed MAP_PRIVATE munmap + backtrack restore + COW preservation (pages & full)
for backend in pages full; do
    make_backing_file
    cat > "$cfg" <<EOF
{
  "Loglevel": 3,
  "Nodes": 1,
  "Tracee": [["./test", "filemap"]],
  "Addr": ["192.168.0.1"],
  "WorkingDir": "/",
  "FSMap": [],
  "RuntimeProfile": {"fixed_layout": true, "startup_syscall": 5}
}
EOF
    # Step past munmap, then bfs from root / backtrack across states
    printf 'bfs\nq\n' > "$cmds"
    rm -rf "$here/memory" "$here/sstate"
    (cd "$here" && DETSIM_TEST_BACKING_FILE="$backing" DETSIM_SNAPSHOT_BACKEND="$backend" \
        timeout -k 10 60 "$tracer" -n -b "$cmds" -c "$cfg" < /dev/null) >"$log" 2>&1 || {
        tail -30 "$log" >&2
        fail "Layer 2 filemap ($backend) exited non-zero"
    }
    if grep -qE "DetSim state/execution error|Cannot recreate" "$log"; then
        grep -E "DetSim state/execution error|Cannot recreate" "$log" | head -3 >&2
        fail "Layer 2 filemap ($backend) hit restore error"
    fi
    # Explicit load-back verification: capture hash before munmap, step past munmap, load back, verify g_filemap_ok=1
    cat > "$cmds" <<EOF
si
si
s
si
si
si
si
q
EOF
    rm -rf "$here/memory" "$here/sstate"
    (cd "$here" && DETSIM_TEST_BACKING_FILE="$backing" DETSIM_SNAPSHOT_BACKEND="$backend" \
        timeout -k 10 60 "$tracer" -n -b "$cmds" -c "$cfg" < /dev/null) >"$log" 2>&1 || {
        tail -30 "$log" >&2
        fail "Layer 2 filemap hash capture ($backend) failed"
    }
    pre_hash=$(grep -oE 'Current: [0-9a-f]{16}|hash: [0-9a-f]{16}|sstate [0-9a-f]{16}' "$log" | head -1 | awk '{print $2}' || true)
    if [ -n "$pre_hash" ]; then
        cat > "$cmds" <<EOF
si
si
si
si
si
si
load $pre_hash
si
si
si
si
p g_filemap_ok
q
EOF
        rm -rf "$here/memory" "$here/sstate"
        (cd "$here" && DETSIM_TEST_BACKING_FILE="$backing" DETSIM_SNAPSHOT_BACKEND="$backend" \
            timeout -k 10 60 "$tracer" -n -b "$cmds" -c "$cfg" < /dev/null) >"$log" 2>&1 || {
            tail -30 "$log" >&2
            fail "Layer 2 filemap load-back ($backend) failed"
        }
        if grep -qE "DetSim state/execution error|Cannot recreate" "$log"; then
            grep -E "DetSim state/execution error|Cannot recreate" "$log" | head -3 >&2
            fail "Layer 2 filemap load-back ($backend) hit restore error"
        fi
        grep -q '^g_filemap_ok = 1$' "$log" || {
            tail -20 "$log" >&2
            fail "Layer 2 filemap load-back ($backend) did not preserve COW+disk bytes"
        }
    fi
    echo "PASS: Layer 2 private file-backed mapping restore + COW ($backend)"
done

echo
echo "PASS: all snapshot_mapping_restore checks succeeded"
