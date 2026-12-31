#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"

make -C "$DETSIM_ROOT" -j"$(nproc)" NP=2 release >/dev/null

gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_server.c" \
  -o "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_server"

mkdir -p "$SCRIPT_DIR/fs_root"
cp "$SCRIPT_DIR/bird_detsim.conf" "$SCRIPT_DIR/fs_root/n0.conf"

cd "$SCRIPT_DIR"
OUT="$(DETSIM_SNAPSHOT_BACKEND=pages timeout 60 bash -c \
  'printf "pct 150 2 10\nq\n" | ../../../../tracer -n -c ./bug06_hunt.json' 2>&1)"

echo "$OUT" | grep -E "\[watchdog\]|Guest spin/infinite loop|PCT_RESULT"
echo "$OUT" | grep -q "Guest spin/infinite loop detected on node 0"
echo "$OUT" | grep -q '"violation":true'

# Resolve the caught PIE RIP against examples/bird/bird/bird (base 0x555555554000)
RIP_HEX="$(echo "$OUT" | sed -n 's/.*rip=0x\([0-9a-fA-F]\+\).*/\1/p' | head -n 1)"
if [[ -n "$RIP_HEX" ]]; then
  OFF_HEX="$(printf '%x' $((0x$RIP_HEX - 0x555555554000)))"
  echo "[hunt_detsim] Resolved watchdog RIP (offset 0x$OFF_HEX):"
  addr2line -f -e "$DETSIM_ROOT/examples/bird/bird/bird" "0x$OFF_HEX" || true
fi
echo "[hunt_detsim] SUCCESS: DetSim independently discovered BUG-06 from cold start!"
