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

gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/rpki_rtr_server.c" -o /tmp/rpki_rtr_server_bug05
gcc -O2 -Wall -Wextra "$DETSIM_ROOT/examples/bird/clients/bgp_peer_bug05.c" -o /tmp/bgp_peer_bug05

cleanup() {
  kill ${RPKI_PID:-} ${PEER_PID:-} 2>/dev/null || true
  wait ${RPKI_PID:-} ${PEER_PID:-} 2>/dev/null || true
}
trap cleanup EXIT

# gr_time=2.000s, r4 settle_time=1.000s. bgp_peer_bug05 signals rpki_rtr_server
# at t_GR + (996..1001)ms so settle_timer and gr_timer fire in the same 1ms io_loop tick.
for offset in 998 999 1000 997 996 1001 995; do
  rm -f /tmp/bird-bug05.ctl /tmp/bird-bug05-gdb.log
  echo "[repro_vanilla] Trying sig_after_close_ms=$offset..."

  /tmp/rpki_rtr_server_bug05 127.0.0.1 18282 -1 0 >/tmp/rpki-bug05.log 2>&1 &
  RPKI_PID=$!
  /tmp/bgp_peer_bug05 127.0.0.1 17905 65002 2 400 "$RPKI_PID" "$offset" >/tmp/peer-bug05.log 2>&1 &
  PEER_PID=$!
  sleep 0.1

  set +e
  timeout 6 gdb -batch \
    -ex "handle SIGPIPE nostop noprint pass" \
    -ex "run -f -c $SCRIPT_DIR/bird_vanilla.conf -s /tmp/bird-bug05.ctl" \
    -ex "bt" \
    -ex "frame 0" \
    -ex "info locals" \
    "$VANILLA_BIRD" >/tmp/bird-bug05-gdb.log 2>&1
  set -e

  kill $RPKI_PID $PEER_PID 2>/dev/null || true
  wait $RPKI_PID $PEER_PID 2>/dev/null || true

  if grep -q "Program received signal SIGSEGV" /tmp/bird-bug05-gdb.log; then
    echo "[repro_vanilla] SUCCESS: Vanilla unmodified BIRD 2.x crashed with SIGSEGV (offset=${offset}ms)!"
    grep -E "Assertion|SIGSEGV|#0 |#1 |#2 |#3 |#4 |tab = " /tmp/bird-bug05-gdb.log | head -n 30
    cp /tmp/bird-bug05-gdb.log "$SCRIPT_DIR/vanilla_sigsegv_gdb.log"
    exit 0
  fi
done

echo "[repro_vanilla] Did not hit SIGSEGV; last log:"
tail -n 30 /tmp/bird-bug05-gdb.log
exit 1
