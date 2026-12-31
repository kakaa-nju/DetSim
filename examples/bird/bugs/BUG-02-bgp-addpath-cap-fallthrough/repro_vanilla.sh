#!/usr/bin/env bash
set -euo pipefail

# Standalone vanilla reproducer for BUG-02 (proto/bgp/packets.c:601-619 bgp_read_capabilities())
# Runs on unmodified upstream CZ-NIC/bird master (7372d1f27), NO -DDETSIM_ADAPT.
BIRD_BIN="${1:-/tmp/bird-vanilla/bird}"
BIRDCL_BIN="${2:-/tmp/bird-vanilla/birdcl}"
TMPDIR="$(mktemp -d /tmp/bird-bug02-XXXXXX)"
trap 'kill $BPID 2>/dev/null || true; rm -rf "$TMPDIR"' EXIT

cat > "$TMPDIR/bird.conf" <<EOF
router id 1.1.1.1;
log "$TMPDIR/bird.log" all;
protocol device {}
protocol static { ipv4; route 10.1.0.0/24 blackhole; }
protocol bgp b1 {
  debug all;
  local 127.0.0.1 port 11793 as 65001;
  neighbor 127.0.0.2 port 11794 as 65002;
  strict bind yes;
  multihop 2;
  passive yes;
  ipv4 {
    add paths on;
    import all;
    export all;
  };
}
EOF

"$BIRD_BIN" -f -c "$TMPDIR/bird.conf" -s "$TMPDIR/bird.ctl" &
BPID=$!
sleep 1

python3 - <<'PY' &
import socket, struct, time

def bgp_msg(mtype, body=b""):
    return b"\xff"*16 + struct.pack("!HB", 19 + len(body), mtype) + body

s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.bind(("127.0.0.2", 0))
s.connect(("127.0.0.1", 11793))
s.settimeout(3.0)

s.recv(4096) # BIRD OPEN

# Build Capabilities Optional Parameter (Option Type 2):
#  - Cap 1 (MP-BGP): IPv4 Unicast (AFI=1, res=0, SAFI=1)
#  - Cap 69 (ADD-PATH): AFI=1, SAFI=1, Send/Receive=0xFF (INVALID per RFC 7911 §4, must be ignored!)
cap_mp = struct.pack("!BBHBB", 1, 4, 1, 0, 1)
cap_addpath_invalid = struct.pack("!BBHBB", 69, 4, 1, 1, 0xFF)
caps = cap_mp + cap_addpath_invalid
opt_param = struct.pack("!BB", 2, len(caps)) + caps
open_body = struct.pack("!BHH4sB", 4, 65002, 30, socket.inet_aton("2.2.2.2"), len(opt_param)) + opt_param

s.sendall(bgp_msg(1, open_body))
s.recv(4096) # BIRD KEEPALIVE
s.sendall(bgp_msg(4))
time.sleep(1.5)
s.close()
PY
PEER_PID=$!
sleep 0.8
echo "=== BIRD log (explicitly claims 'ignoring' unknown value 255) ==="
grep -E "ADD-PATH|unknown value|established" "$TMPDIR/bird.log" || true
echo "=== BIRD 'show protocols all b1' while Established (BUG: ADD-PATH rx/tx STILL ENABLED!) ==="
"$BIRDCL_BIN" -s "$TMPDIR/bird.ctl" "show protocols all b1" | grep -i -E "BGP state:|add paths|Neighbor caps" || true
wait $PEER_PID || true
