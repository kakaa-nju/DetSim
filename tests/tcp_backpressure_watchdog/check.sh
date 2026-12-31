#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

make -C "$DETSIM_ROOT" -j"$(nproc)" NP=2 release >/dev/null

gcc -O2 -Wall -Wextra "$SCRIPT_DIR/tcp_backpressure_test.c" -o "$SCRIPT_DIR/tcp_backpressure_test"
gcc -O2 -Wall -Wextra "$SCRIPT_DIR/spin_test.c" -o "$SCRIPT_DIR/spin_test"

# Test A: Finite TCP SO_RCVBUF capacity, partial write, EAGAIN, and POLLOUT wakeup
cat > "$SCRIPT_DIR/cfg_bp.json" <<'EOF'
{
  "Loglevel": 3,
  "Nodes": 2,
  "Tracee": [
    ["./tcp_backpressure_test", "client"],
    ["./tcp_backpressure_test", "server"]
  ],
  "Addr": ["10.0.0.1", "10.0.0.2"],
  "WorkingDir": "/"
}
EOF

OUT_A="$(cd "$SCRIPT_DIR" && DETSIM_SNAPSHOT_BACKEND=pages timeout 20 bash -c '
  printf "pct 200 2 3\nq\n" | ../../tracer -n -c ./cfg_bp.json
' 2>&1)"
echo "$OUT_A" | grep -q "PCT_RESULT"
echo "$OUT_A" | grep -q '"violation":false'

# Test B: Guest user-space infinite loop watchdog (StepTimeoutMs)
cat > "$SCRIPT_DIR/cfg_spin.json" <<'EOF'
{
  "Loglevel": 3,
  "Nodes": 2,
  "Tracee": [
    ["./spin_test"],
    ["./spin_test"]
  ],
  "Addr": ["10.0.0.1", "10.0.0.2"],
  "WorkingDir": "/",
  "StepTimeoutMs": 150
}
EOF

OUT_B="$(cd "$SCRIPT_DIR" && DETSIM_SNAPSHOT_BACKEND=pages timeout 20 bash -c '
  printf "guided 20 --max-states 20\nq\n" | ../../tracer -n -c ./cfg_spin.json
' 2>&1)"
echo "$OUT_B" | grep -q "Guest spin/infinite loop detected on node 0"
echo "$OUT_B" | grep -q '"violation":true'

rm -f "$SCRIPT_DIR/tcp_backpressure_test" "$SCRIPT_DIR/spin_test" "$SCRIPT_DIR/cfg_bp.json" "$SCRIPT_DIR/cfg_spin.json"
echo "PASS: tcp_backpressure_watchdog (TCP buffer backpressure + guest spin watchdog)"
