#!/usr/bin/env bash
set -euo pipefail

# Standalone vanilla reproducer for BUG-04:
#   proto/bgp/bgp.c:1275, 1510-1522 — Leaked p->gr_timer after LLGR stale_timer expires
#   kills subsequent healthy BS_ESTABLISHED BGP session!
# Runs on unmodified upstream CZ-NIC/bird master (7372d1f27), NO -DDETSIM_ADAPT.
BIRD_BIN="${1:-/tmp/bird-vanilla/bird}"
BIRDCL_BIN="${2:-/tmp/bird-vanilla/birdcl}"
TMPDIR="$(mktemp -d /tmp/bird-bug04-XXXXXX)"
trap 'kill $BPID 2>/dev/null || true; rm -rf "$TMPDIR"' EXIT

cat > "$TMPDIR/r0.conf" <<EOF
router id 1.1.1.1;
log "$TMPDIR/r0.log" all;
protocol device {}
protocol bgp b1 {
  debug all;
  local 127.0.0.1 port 11810 as 65001;
  neighbor 127.0.0.2 port 11811 as 65002;
  strict bind yes; multihop 2;
  passive yes;
  graceful restart yes;
  graceful restart time 4;
  long lived graceful restart yes;
  long lived stale time 2;
  ipv4 { import all; export all; };
}
EOF

"$BIRD_BIN" -f -c "$TMPDIR/r0.conf" -s "$TMPDIR/r0.ctl" &
BPID=$!
sleep 1

python3 - <<'PY'
import socket, struct, time

def bgp_msg(mtype, body=b""):
    return b"\xff"*16 + struct.pack("!HB", 19 + len(body), mtype) + body

def build_open(gr_time=4, gr_fwd=False, llgr_time=2, llgr_fwd=False, with_llgr=True):
    caps = struct.pack("!BBHBB", 1, 4, 1, 0, 1)  # MP-BGP IPv4 Unicast
    # Cap 64: GR (flags=0x80 if restart, time=gr_time, AFI=1, SAFI=1, af_flags=0x80 if fwd)
    gr_hdr = (0x8000 if gr_fwd else 0) | (gr_time & 0x0fff)
    caps += struct.pack("!BBHHBB", 64, 6, gr_hdr, 1, 1, 0x80 if gr_fwd else 0)
    if with_llgr:
        # Cap 71: LLGR (AFI=1, SAFI=1, flags=0x80 if fwd, stale_time 3 bytes)
        caps += struct.pack("!BBHBBB", 71, 7, 1, 1, 0x80 if llgr_fwd else 0,
                            (llgr_time >> 16) & 0xff) + struct.pack("!H", llgr_time & 0xffff)
    opt = struct.pack("!BB", 2, len(caps)) + caps
    return bgp_msg(1, struct.pack("!BHH4sB", 4, 65002, 30, socket.inet_aton("2.2.2.2"), len(opt)) + opt)

def connect_peer():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.2", 0))
    s.connect(("127.0.0.1", 11810))
    s.settimeout(5.0)
    return s

# 1. Session 1: Establish with GR(4s) + LLGR(2s)
print("[1] Session 1: Establish with GR(4s) + LLGR(2s)")
s1 = connect_peer()
s1.recv(4096)
s1.sendall(build_open(gr_time=4, gr_fwd=False, llgr_time=2, llgr_fwd=False, with_llgr=True))
s1.recv(4096)
s1.sendall(bgp_msg(4))
time.sleep(0.3)

# 2. Crash #1 -> R0 enters GR (4s), then at t=4s enters LLGR (stale_timer=2s)
print("[2] Crash #1: waiting 4.5s for GR timeout -> LLGR stale_timer(2s) starts")
s1.close()
time.sleep(4.5)

# 3. Session 2: Reconnect during LLGR (preserving forwarding!) and Crash #2 BEFORE EoR
#    -> re-arms p->gr_timer(4s) while c->stale_timer(~1.5s left) is still running!
print("[3] Session 2: Reconnect during LLGR, then Crash #2 before EoR (arms gr_timer=4s)")
s2 = connect_peer()
s2.recv(4096)
s2.sendall(build_open(gr_time=4, gr_fwd=True, llgr_time=2, llgr_fwd=True, with_llgr=True))
s2.recv(4096)
s2.sendall(bgp_msg(4))
time.sleep(0.3)
s2.close()

# 4. Wait 2.0s: c->stale_timer fires -> bgp_graceful_restart_done() sets gr_active_num=0
#    BUG: p->gr_timer is NOT stopped (~2.0s still remaining)!
print("[4] Waiting 2.0s for LLGR stale_timer to expire (gr_active_num->0, p->gr_timer LEAKED!)")
time.sleep(2.0)

# 5. Session 3: Establish healthy session WITHOUT LLGR (p->llgr_ready=0, p->gr_active_num==0)
#    BUG: bgp_conn_enter_established_state() checks `if (p->gr_active_num) tm_stop(p->gr_timer);`
#    which is FALSE! So leaked p->gr_timer stays armed and KILLS Session 3 ~2s later!
print("[5] Session 3: Establish healthy session (GR-only, no LLGR); waiting for leaked gr_timer...")
s3 = connect_peer()
s3.recv(4096)
s3.sendall(build_open(gr_time=4, gr_fwd=False, with_llgr=False))
s3.recv(4096)
s3.sendall(bgp_msg(4))
time.sleep(3.0)
data = b""
try:
    s3.settimeout(0.5)
    data = s3.recv(4096)
except Exception:
    pass
print(f"[6] After 3s on healthy Session 3: recv={len(data)} bytes (0 = KILLED BY LEAKED gr_timer!)")
s3.close()
PY

echo "=== R0 BIRD log (notice 'Neighbor graceful restart timeout' KILLING healthy Session 3!) ==="
grep -E "BGP session established|graceful restart|Long-lived|BGP session closed|State changed to stop" "$TMPDIR/r0.log" || true
