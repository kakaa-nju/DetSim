#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
VANILLA_BIRD="${VANILLA_BIRD:-/tmp/bird-vanilla-build/bird}"

if [[ ! -x "$VANILLA_BIRD" ]]; then
  echo "[repro_vanilla] Building vanilla unmodified BIRD 2.x (commit 7372d1f27)..."
  rm -rf /tmp/bird-vanilla-build
  mkdir -p /tmp/bird-vanilla-build
  git -C "$DETSIM_ROOT/examples/bird/bird" archive 7372d1f27 | tar -x -C /tmp/bird-vanilla-build
  (cd /tmp/bird-vanilla-build && autoreconf -fi && ./configure --with-protocols=bgp,rpki,static,pipe --disable-client && make -j"$(nproc)") >/dev/null 2>&1
fi

gcc -O2 -Wall -Wextra -Wno-unused-function "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_bug06.c" -o /tmp/rpki_rtr_bug06

cleanup() {
  kill -9 ${GDB_PID:-} ${RPKI_PID:-} 2>/dev/null || true
  wait ${GDB_PID:-} ${RPKI_PID:-} 2>/dev/null || true
}
trap cleanup EXIT

rm -f /tmp/bird-bug06.ctl /tmp/bird-bug06-gdb.log /tmp/rpki-bug06.log
/tmp/rpki_rtr_bug06 127.0.0.1 18286 >/tmp/rpki-bug06.log 2>&1 &
RPKI_PID=$!
sleep 0.1

# Run vanilla BIRD under gdb so we can capture the live infinite-loop backtrace
gdb -batch \
  -ex "handle SIGPIPE nostop noprint pass" \
  -ex "handle SIGTERM nostop print pass" \
  -ex "run -f -c $SCRIPT_DIR/bird_vanilla.conf -s /tmp/bird-bug06.ctl" \
  -ex "bt" \
  "$VANILLA_BIRD" >/tmp/bird-bug06-gdb.log 2>&1 &
GDB_PID=$!

sleep 1.8
BIRD_PID=$(pgrep -P "$GDB_PID" -x bird || true)
if [[ -z "$BIRD_PID" ]]; then
  echo "[repro_vanilla] BIRD already exited!"
  cat /tmp/bird-bug06-gdb.log
  exit 1
fi

# Send SIGTERM: a healthy BIRD exits immediately; a hung BIRD in rpki_tx_hook ignores SIGTERM!
kill -TERM "$BIRD_PID" 2>/dev/null || true
sleep 0.5

if ! kill -0 "$BIRD_PID" 2>/dev/null; then
  echo "[repro_vanilla] BIRD exited on SIGTERM (did not hang)."
  cat /tmp/bird-bug06-gdb.log
  exit 1
fi

# Interrupt BIRD with SIGINT so gdb prints the exact backtrace of the infinite loop
kill -INT "$BIRD_PID" 2>/dev/null || true
wait "$GDB_PID" || true

cp /tmp/bird-bug06-gdb.log "$SCRIPT_DIR/vanilla_hang_gdb.log"
grep -E "SIGTERM|SIGINT|#0 |#1 |#2 |#3 |#4 |#5 |#6 " /tmp/bird-bug06-gdb.log
grep -q "rpki_tx_hook" /tmp/bird-bug06-gdb.log
echo "[repro_vanilla] SUCCESS: Vanilla unmodified BIRD 2.x permanently hung at 100% CPU in rpki_tx_hook()!"
