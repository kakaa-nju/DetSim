#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"

make -C "$DETSIM_ROOT" -j"$(nproc)" NP=3 release >/dev/null

gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug05.c" \
  -o "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug05"
gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_server.c" \
  -o "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_server"

if [[ ! -f "$DETSIM_ROOT/examples/bird/plugins/check_bird_np3.so" ]]; then
  INCS=$(find "$DETSIM_ROOT/src" -type d | sed 's/^/-I/' | tr '\n' ' ')
  g++ -shared -fPIC -O2 -std=c++20 -DNP=3 $INCS \
    "$DETSIM_ROOT/examples/bird/plugins/check_bird.cpp" \
    -o "$DETSIM_ROOT/examples/bird/plugins/check_bird_np3.so"
fi

mkdir -p "$SCRIPT_DIR/fs_root"
cp "$SCRIPT_DIR/bird_detsim.conf" "$SCRIPT_DIR/fs_root/n0.conf"

cd "$SCRIPT_DIR"
OUT="$(DETSIM_SNAPSHOT_BACKEND=pages timeout 60 bash -c \
  '(cat init_bug05.cmds; printf "guided 100 --max-states 3000\nq\n") | ../../../../tracer -n -c ./bug05_hunt.json' 2>&1)"

echo "$OUT" | grep -E "VIOLATION P6|User check failed|GUIDED_RESULT|SEARCH_WORK|SIGSEGV|signal 11"
echo "$OUT" | grep -q "VIOLATION P6"
echo "$OUT" | grep -q '"violation":true'
echo "[hunt_detsim] SUCCESS: DetSim automated guided exploration discovered BUG-05!"
