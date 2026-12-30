#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"

make -C "$DETSIM_ROOT" -j"$(nproc)" NP=2 release >/dev/null

if [[ ! -x "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug04_hunt" ]]; then
  gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug04_hunt.c" \
    -o "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug04_hunt"
fi

if [[ ! -f "$DETSIM_ROOT/examples/bird/plugins/check_bird_np2.so" ]]; then
  INCS=$(find "$DETSIM_ROOT/src" -type d | sed 's/^/-I/' | tr '\n' ' ')
  g++ -shared -fPIC -O2 -std=c++20 -DNP=2 $INCS \
    "$DETSIM_ROOT/examples/bird/plugins/check_bird.cpp" \
    -o "$DETSIM_ROOT/examples/bird/plugins/check_bird_np2.so"
fi

cd "$SCRIPT_DIR"
OUT="$(DETSIM_SNAPSHOT_BACKEND=pages timeout 120 bash -c \
  '(cat init_bug04.cmds; printf "guided 100 --max-states 5000\nq\n") | ../../../../tracer -n -c ./bug04_hunt.json' 2>&1)"

echo "$OUT" | grep -E "VIOLATION P5|User check failed|GUIDED_RESULT|SEARCH_WORK"
echo "$OUT" | grep -q "VIOLATION P5 (leaked_gr_timer_on_established)"
echo "$OUT" | grep -q '"violation":true'
