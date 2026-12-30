#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
make -C "$SCRIPT_DIR" >/dev/null
make -C "$ROOT" -j"$(nproc)" NP=1 release >/dev/null
OUT="$(cd "$SCRIPT_DIR" && DETSIM_SNAPSHOT_BACKEND=pages timeout 15 bash -c 'printf "bfs --quiet\nq\n" | ../../tracer -n -c ./cfg.json' 2>&1)"
echo "$OUT" | grep -q '"exit_codes":\[0\]' || { echo "FAIL: tracee did not exit 0"; echo "$OUT" | tail -n 20; exit 1; }
echo "PASS: sockopt_prctl"
