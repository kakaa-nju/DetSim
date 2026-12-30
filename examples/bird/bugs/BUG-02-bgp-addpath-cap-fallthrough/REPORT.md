Subject: BGP: Ignore ADD-PATH capability on unknown send/receive value

Affected version: BIRD 2.20.0+ (master commit 7372d1f27c4d)
Introduced-In: d15b0b0a1b (2016-12-07)
Channel assessment (SECURITY.md / doc/nonbugs.md):
  Not listed in doc/nonbugs.md. Does not grant a BGP peer privileges beyond
  what a configured peer already has (a peer can already advertise valid
  ADD-PATH values 1..3), so reporting via bird-users@network.cz.

Summary
-------
In bgp_read_capabilities() (proto/bgp/packets.c:611-630, case 69 for RFC 7911
ADD-PATH capability), BIRD validates each 4-byte entry before applying it:

  for (i = 0; i < cl; i += 4)
  {
    byte val = pos[2+i+3];
    if (!val || (val > BGP_ADD_PATH_FULL))
    {
      log(L_WARN "%s: Got ADD-PATH capability with unknown value %u, ignoring",
          p->p.name, val);
      break;
    }
  }

  for (i = 0; i < cl; i += 4)
  {
    af = get_af3(pos+2+i);
    ac = bgp_get_af_caps(&caps, af);
    ac->add_path = pos[2+i+3];
  }
  break;

The `break;` inside the validation `for` loop only exits that `for` loop
instead of `case 69`. Execution falls straight through into the second `for`
loop and unconditionally stores the invalid byte (for example 0xff or 0x05)
into `ac->add_path`.

Because bgp_conn_enter_established_state() (proto/bgp/bgp.c:1334-1335) tests
bitmasks `(rem->add_path & BGP_ADD_PATH_RX)` and
`(rem->add_path & BGP_ADD_PATH_TX)`, any unknown value with bit 0 or bit 1
set silently enables ADD-PATH RX/TX on the session even though BIRD logged
that it ignored the capability, violating RFC 7911 Section 4 and causing
NLRI framing mismatches.

Reproducer (no external dependencies)
-------------------------------------
Minimal bird.conf:

  router id 1.1.1.1;
  log "/tmp/bird-addpath.log" all;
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

Start BIRD:

  bird -f -c /tmp/bird-addpath.conf -s /tmp/bird-addpath.ctl

Run Python 3 peer script:

  import socket, struct, time

  def bgp_msg(mtype, body=b""):
      return b"\xff" * 16 + struct.pack("!HB", 19 + len(body), mtype) + body

  s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  s.bind(("127.0.0.2", 0))
  s.connect(("127.0.0.1", 11793))
  s.settimeout(3.0)

  s.recv(4096)  # BIRD OPEN

  # Cap 1 (MP-BGP IPv4 Unicast) + Cap 69 (ADD-PATH IPv4 Unicast, val=0xFF)
  caps = struct.pack("!BBHBB", 1, 4, 1, 0, 1) + struct.pack("!BBHBB", 69, 4, 1, 1, 0xFF)
  opt_param = struct.pack("!BB", 2, len(caps)) + caps
  open_body = struct.pack("!BHH4sB", 4, 65002, 30,
                          socket.inet_aton("2.2.2.2"), len(opt_param)) + opt_param

  s.sendall(bgp_msg(1, open_body))
  s.recv(4096)  # BIRD KEEPALIVE
  s.sendall(bgp_msg(4))
  time.sleep(1.5)
  s.close()

Observed output:

  $ grep -E "ADD-PATH|established" /tmp/bird-addpath.log
  2026-12-30 18:55:58.587 <WARN> b1: Got ADD-PATH capability with unknown value 255, ignoring
  2026-12-30 18:55:58.587 <TRACE> b1: BGP session established

While Established, `ac->add_path` is 255 (0xff) instead of 0, so
`c->add_path_rx` and `c->add_path_tx` are both enabled despite the warning.

Expected behavior:
Per RFC 7911 Section 4, when any entry in the ADD-PATH capability contains
an unknown Send/Receive value (0 or > 3), the capability should be ignored
without modifying `ac->add_path`.

Proposed Patch
--------------
Suggested commit message (per doc/style.md):

  BGP: Ignore ADD-PATH capability on unknown send/receive value

  When an ADD-PATH capability contained an unknown send/receive value,
  the validation loop previously broke only out of the first loop and
  fell through into the second loop that applied the capability anyway.
  Skip applying the capability when validation fails.

  Target: patch
  Introduced-In: d15b0b0a1b

Diff (rooted on master 7372d1f27c4d):

diff --git a/proto/bgp/packets.c b/proto/bgp/packets.c
index 111111111..222222222 100644
--- a/proto/bgp/packets.c
+++ b/proto/bgp/packets.c
@@ -612,15 +612,19 @@ bgp_read_capabilities(struct bgp_conn *conn, byte *pos, int len)
       if (cl % 4)
 	goto err;
 
+      int invalid = 0;
       for (i = 0; i < cl; i += 4)
       {
 	byte val = pos[2+i+3];
 	if (!val || (val > BGP_ADD_PATH_FULL))
 	{
 	  log(L_WARN "%s: Got ADD-PATH capability with unknown value %u, ignoring",
 	      p->p.name, val);
+	  invalid = 1;
 	  break;
 	}
       }
+      if (invalid)
+	break;
 
       for (i = 0; i < cl; i += 4)
       {
