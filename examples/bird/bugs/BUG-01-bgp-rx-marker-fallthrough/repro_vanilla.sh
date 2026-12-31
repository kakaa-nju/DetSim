#!/usr/bin/env bash
set -euo pipefail

# Standalone vanilla reproducer for BUG-01 (proto/bgp/packets.c:4048-4064 bgp_rx())
# Runs on unmodified upstream CZ-NIC/bird master (7372d1f27), NO -DDETSIM_ADAPT.
BIRD_BIN="${1:-/tmp/bird-vanilla/bird}"
BIRDCL_BIN="${2:-/tmp/bird-vanilla/birdcl}"
TMPDIR="$(mktemp -d /tmp/bird-bug01-XXXXXX)"
trap 'kill $BPID 2>/dev/null || true; rm -rf "$TMPDIR"' EXIT

cat > "$TMPDIR/bird.conf" <<EOF
router id 1.1.1.1;
log "$TMPDIR/bird.log" all;
protocol device {}
protocol bgp b1 {
  debug all;
  local 127.0.0.1 port 11791 as 65001;
  neighbor 127.0.0.2 port 11792 as 65002;
  strict bind yes;
  multihop 2;
  passive yes;
  disable after cease yes;
  ipv4 { import all; export all; };
}
EOF

"$BIRD_BIN" -f -c "$TMPDIR/bird.conf" -s "$TMPDIR/bird.ctl" &
BPID=$!
sleep 1

python3 - <<'PY'
import socket, struct, time

def bgp_msg(mtype, body=b""):
    return b"\xff"*16 + struct.pack("!HB", 19 + len(body), mtype) + body

s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.bind(("127.0.0.2", 0))
s.connect(("127.0.0.1", 11791))
s.settimeout(3.0)

# Receive BIRD's OPEN
bird_open = s.recv(4096)
# Send valid OPEN (ver=4, as=65002, hold=30, id=2.2.2.2, optlen=0)
s.sendall(bgp_msg(1, struct.pack("!BHH4sB", 4, 65002, 30, socket.inet_aton("2.2.2.2"), 0)))
# Exchange KEEPALIVE -> Established
s.recv(4096)
s.sendall(bgp_msg(4))
time.sleep(0.3)

# Send 21-byte packet with INVALID MARKER (byte 0 = 0x00 instead of 0xff),
# valid length=21, type=3 (NOTIFICATION), code=6 (Cease), subcode=2 (Admin Shutdown).
# Per RFC 4271 §6.1, BIRD MUST reject with NOTIFICATION(1, 1) "Connection Not Synchronized"
# and MUST NOT parse the packet body or disable the protocol!
bad_pkt = b"\x00" + b"\xff"*15 + struct.pack("!HBBB", 21, 3, 6, 2)
s.sendall(bad_pkt)
time.sleep(0.3)
resp = s.recv(4096)
s.close()

if len(resp) >= 21 and resp[18] == 3:
    print(f"[PEER] Received NOTIFICATION from BIRD: code={resp[19]} subcode={resp[20]} (RFC 4271 expects code=1 subcode=1)")
else:
    print(f"[PEER] Received {len(resp)} bytes: {resp.hex()}")
PY

sleep 0.5
echo "=== BIRD protocol status (check if permanently disabled by corrupted marker!) ==="
"$BIRDCL_BIN" -s "$TMPDIR/bird.ctl" "show protocols"
echo "=== Relevant BIRD log lines ==="
grep -E "Not synchronized|Received:|Disabled after Cease|Sending NOTIFICATION" "$TMPDIR/bird.log" || true
