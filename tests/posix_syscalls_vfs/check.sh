#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

make -C "$here" >/dev/null

out=$(mktemp)
trap 'rm -f "$out"; rm -rf "$here/memory" "$here/sstate"' EXIT

make -C "$root" -j"$(nproc)" NP=1 >/dev/null
rm -rf "$here/memory" "$here/sstate"
(cd "$here" && DETSIM_SNAPSHOT_BACKEND=pages timeout 120 "$root/tracer" -n -a -c cfg.json) > "$out" 2>&1 || {
    echo "FAIL: tracer exited for posix_syscalls_vfs" >&2
    tail -40 "$out" >&2
    exit 1
}
if grep -qE "FAIL:|DetSim state/execution error|Assertion \"" "$out"; then
    echo "FAIL: posix_syscalls_vfs reported failure" >&2
    grep -E "PASS:|FAIL:|DetSim state/execution error|Assertion \"" "$out" | head -20 >&2
    exit 1
fi
for tag in getrusage wait4 prlimit64_write urandom open_fd_unlink open_fd_rename; do
    if ! grep -q "PASS:$tag" "$out"; then
        echo "FAIL: missing PASS:$tag" >&2
        tail -30 "$out" >&2
        exit 1
    fi
done
echo "PASS: posix_syscalls_vfs (6 checks)"
