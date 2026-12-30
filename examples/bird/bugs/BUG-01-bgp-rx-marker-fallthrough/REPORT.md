Subject: BGP: Stop processing packet after invalid marker error

Affected version: BIRD 2.20.0+ (master commit 7372d1f27c4d)
Introduced-In: 3fdbafb6f4 (2000-03-30)
Channel assessment (SECURITY.md / doc/nonbugs.md):
  Not listed in doc/nonbugs.md. Does not grant a BGP peer privileges beyond
  what a configured peer already has (a peer can already send a valid Cease
  NOTIFICATION with a valid marker), so reporting via bird-users@network.cz.

Summary
-------
In bgp_rx() (proto/bgp/packets.c:4048-4064), when a received BGP message
contains an invalid 16-byte marker (any byte != 0xff), BIRD calls
bgp_error(conn, 1, 1, NULL, 0) to report "Connection Not Synchronized"
(RFC 4271 Section 6.1) and transitions the connection to BS_CLOSE, then
executes `break;`.

Because `break;` is inside the inner `for (i = 0; i < 16; i++)` loop, it
only exits the marker check loop rather than the enclosing `while` loop.
Execution falls through to the message length check and bgp_rx_packet() on
the corrupted frame after the connection has already entered BS_CLOSE:

1. If the corrupted frame has length >= 21 and type == 3 (PKT_NOTIFICATION),
   bgp_rx_notification() does not check conn->state and parses the frame as
   a valid NOTIFICATION. With `disable after cease yes`, an unsynchronized
   frame carrying Cease/Administrative Shutdown (6, 2) permanently disables
   the BGP protocol (`p->p.disabled = 1`).
2. If the length is out of range, bgp_error(conn, 1, 2, ...) runs a second
   time and overwrites the scheduled NOTIFICATION (1, 1) with (1, 2).
3. If the length is valid and type is OPEN, UPDATE, KEEPALIVE, or
   ROUTE_REFRESH, the handler sees conn->state == BS_CLOSE and calls
   bgp_error(conn, 5, fsm_err_subcode[BS_CLOSE], NULL, 0), overwriting
   NOTIFICATION (1, 1) with (5, 0).

Reproducer (no external dependencies)
-------------------------------------
Minimal bird.conf:

  router id 1.1.1.1;
  log "/tmp/bird-marker.log" all;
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

Start BIRD:

  bird -f -c /tmp/bird-marker.conf -s /tmp/bird-marker.ctl

Run Python 3 peer script:

  import socket, struct, time

  def bgp_msg(mtype, body=b""):
      return b"\xff" * 16 + struct.pack("!HB", 19 + len(body), mtype) + body

  s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  s.bind(("127.0.0.2", 0))
  s.connect(("127.0.0.1", 11791))
  s.settimeout(3.0)

  s.recv(4096)  # BIRD OPEN
  s.sendall(bgp_msg(1, struct.pack("!BHH4sB", 4, 65002, 30,
                                   socket.inet_aton("2.2.2.2"), 0)))
  s.recv(4096)  # BIRD KEEPALIVE
  s.sendall(bgp_msg(4))
  time.sleep(0.3)

  # Invalid marker (byte 0 = 0x00), len=21, type=3 (NOTIFICATION), Cease 6.2
  bad_pkt = b"\x00" + b"\xff" * 15 + struct.pack("!HBBB", 21, 3, 6, 2)
  s.sendall(bad_pkt)
  time.sleep(0.3)
  s.close()

Observed output:

  $ birdcl -s /tmp/bird-marker.ctl "show protocols"
  Name       Proto      Table      State  Since         Info
  b1         BGP        ---        down   16:56:20.337  BGP Error: Connection not synchronized

  $ grep -E "Received:|Disabled after Cease" /tmp/bird-marker.log
  2026-12-30 16:56:20.337 <RMT> b1: Received: Administrative shutdown
  2026-12-30 16:56:20.337 <INFO> b1: Disabled after Cease notification

Expected behavior:
BIRD should send NOTIFICATION (1, 1) "Connection Not Synchronized" and stop
processing the buffer immediately, without invoking bgp_rx_packet() or
disabling the protocol.

Proposed Patch
--------------
Suggested commit message (per doc/style.md):

  BGP: Stop processing packet after invalid marker error

  When an incoming BGP message fails the 16-byte marker check, the loop
  previously used break inside the inner marker loop, falling through to
  length validation and packet dispatch on the already closing connection.
  Return immediately after reporting the synchronization error.

  Target: patch
  Introduced-In: 3fdbafb6f4

Diff (rooted on master 7372d1f27c4d):

diff --git a/proto/bgp/packets.c b/proto/bgp/packets.c
index 111111111..222222222 100644
--- a/proto/bgp/packets.c
+++ b/proto/bgp/packets.c
@@ -4049,7 +4049,7 @@ bgp_rx(sock *sk, uint size)
 	if (pkt_start[i] != 0xff)
 	  {
 	    bgp_error(conn, 1, 1, NULL, 0);
-	    break;
+	    return 0;
 	  }
       len = get_u16(pkt_start+16);
       if ((len < BGP_HEADER_LENGTH) || (len > bgp_max_packet_length(conn)))
