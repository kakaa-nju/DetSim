#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

make -C "$here" >/dev/null

out=$(mktemp)
trap 'rm -f "$out"; rm -rf "$here/memory" "$here/sstate"' EXIT

make -C "$root" -j"$(nproc)" NP=2 >/dev/null
rm -rf "$here/memory" "$here/sstate"
(
  cd "$here"
  DETSIM_SNAPSHOT_BACKEND=pages timeout 60 "$root/tracer" -n -c cfg.json <<'EOF'
net status
net isolate 0
net status
net heal 0
net status
bfs
q
EOF
) > "$out" 2>&1 || {
    echo "FAIL: tracer exited for net_partition" >&2
    tail -40 "$out" >&2
    exit 1
}
if grep -qE "FAIL:|DetSim state/execution error|Assertion \"" "$out"; then
    echo "FAIL: net_partition reported failure" >&2
    tail -40 "$out" >&2
    exit 1
fi
grep -q "Node 0 drop_mask=0x2" "$out" || { echo "FAIL: isolate drop_mask not observed" >&2; exit 1; }
grep -q "Network heal applied to node 0" "$out" || { echo "FAIL: heal not observed" >&2; exit 1; }
echo "PASS: net_partition (CLI isolate/heal + BFS)"
