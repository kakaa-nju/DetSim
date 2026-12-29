#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

make -C "$here" >/dev/null

out1=$(mktemp)
out2=$(mktemp)
trap 'rm -f "$out1" "$out2"; rm -rf "$here/memory" "$here/sstate"' EXIT

# 1. Local single-node tests: chmod/fchmod/fchmodat, readv (file/pipe/eventfd), shutdown errors
make -C "$root" -j"$(nproc)" NP=1 >/dev/null
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && DETSIM_SNAPSHOT_BACKEND=pages timeout 120 "$root/tracer" -n -a -c local_syscalls.json) > "$out1" 2>&1 || {
    echo "FAIL: tracer exited for local_syscalls" >&2
    tail -40 "$out1" >&2
    exit 1
}
if grep -qE "FAIL:|DetSim state/execution error|Assertion \"" "$out1"; then
    echo "FAIL: local_syscalls reported failure" >&2
    grep -E "PASS:|FAIL:|DetSim state/execution error|Assertion \"" "$out1" | head -20 >&2
    exit 1
fi
for tag in chmod_fchmod_fchmodat readv_file readv_pipe readv_eventfd shutdown_errors; do
    if ! grep -q "PASS:$tag" "$out1"; then
        echo "FAIL: missing PASS:$tag" >&2
        tail -30 "$out1" >&2
        exit 1
    fi
done
echo "PASS: local_syscalls (5 checks)"

# 2. Two-node TCP test: blocking readv + SHUT_WR/SHUT_RD half-close + poll revents
make -C "$root" -j"$(nproc)" NP=2 >/dev/null
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && DETSIM_SNAPSHOT_BACKEND=pages timeout 120 "$root/tracer" -n -a -c tcp_halfclose.json) > "$out2" 2>&1 || {
    echo "FAIL: tracer exited for tcp_halfclose" >&2
    tail -40 "$out2" >&2
    exit 1
}
if grep -qE "FAIL:|DetSim state/execution error|Assertion \"" "$out2"; then
    echo "FAIL: tcp_halfclose reported failure" >&2
    grep -E "PASS:|FAIL:|DetSim state/execution error|Assertion \"" "$out2" | head -20 >&2
    exit 1
fi
for tag in server_tcp_readv_shutdown client_tcp_readv_shutdown; do
    if ! grep -q "PASS:$tag" "$out2"; then
        echo "FAIL: missing PASS:$tag" >&2
        tail -30 "$out2" >&2
        exit 1
    fi
done
echo "PASS: tcp_halfclose (2 checks)"
