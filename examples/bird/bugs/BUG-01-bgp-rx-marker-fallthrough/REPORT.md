# BUG-01: `bgp_rx()` Invalid Marker `break;` Fall-Through Executes Post-Close Packet Handlers

- **Target**: Upstream `CZ-NIC/bird` `master` (`7372d1f27`, BIRD 2.20.0+, 2026-12-26)
- **Location**: `proto/bgp/packets.c:4048-4064` (`bgp_rx()`)
- **Status**: Confirmed unfixed on upstream `master`; reproduced both deterministically in DetSim (`check_bird_np2.so`, `VIOLATION P4`) and on vanilla unmodified BIRD 2.x (`repro_vanilla.sh`).

## Root Cause

In `bgp_rx()` (`proto/bgp/packets.c:4044-4064`):
```c
  while (end >= pkt_start + BGP_HEADER_LENGTH)
    {
      if ((conn->state == BS_CLOSE) || (conn->sk != sk))
        return 0;
      for(i=0; i<16; i++)
        if (pkt_start[i] != 0xff)
          {
            bgp_error(conn, 1, 1, NULL, 0);
            break; // BUG: breaks out of inner `for`, NOT outer `while`!
          }
      len = get_u16(pkt_start+16);
      if ((len < BGP_HEADER_LENGTH) || (len > bgp_max_packet_length(conn)))
        {
          bgp_error(conn, 1, 2, pkt_start+16, 2);
          break;
        }
      if (end < pkt_start + len)
        break;
      bgp_rx_packet(conn, pkt_start, len);
      pkt_start += len;
    }
```

When a BGP frame has any marker byte `!= 0xff`, `bgp_error(conn, 1, 1, NULL, 0)` transitions `conn->state` to `BS_CLOSE` and schedules `NOTIFICATION(1, 1)` (RFC 4271 §6.1: *Connection Not Synchronized*), but `break;` only exits the `for(i=0; i<16; i++)` loop. Execution falls straight through into the length check and `bgp_rx_packet(conn, pkt_start, len)` on the corrupted, already-closing frame:
1. **Spoofed Cease / Permanent Protocol Disable**: If `len >= 21` and `type == 3` (`PKT_NOTIFICATION`, e.g. Cease/Administrative Shutdown `6.2`), `bgp_rx_notification()` does **not** check `conn->state`. It parses the unsynchronized bytes as a real NOTIFICATION, logs `Received: Administrative shutdown`, overwrites error state, and—when `disable after cease yes` is configured—**permanently disables the BGP protocol (`p->p.disabled = 1`)** from a corrupted/unsynchronized TCP stream.
2. **Wrong RFC 4271 NOTIFICATION Code**: If `len` is invalid, `bgp_error(conn, 1, 2, ...)` overwrites `(1, 1)` with `(1, 2)`. If `len` is valid and `type` is `OPEN`/`UPDATE`/`KEEPALIVE`/`ROUTE_REFRESH`, the handler sees `conn->state == BS_CLOSE` and calls `bgp_error(conn, 5, fsm_err_subcode[BS_CLOSE]=0, NULL, 0)`, overwriting `(1, 1)` with `(5, 0)`.

## Reproduction

### 1. Deterministic DetSim Reproduction
```bash
./repro_detsim.sh
```
Observed output:
```text
b1: BGP session established
b1: Received: Administrative shutdown
b1: Disabled after Cease notification
[check_bird] VIOLATION P4 (protocol_disabled_after_rx_notification) node=0 conn=1 proto.disabled=1 notify=(6,2)
User check failed at sys_state 53c8f0f6f14deac3!
Reach illegal state.
```

### 2. Standalone Vanilla BIRD 2.x Reproduction (Unmodified `CZ-NIC/bird` `master` `7372d1f27`)
```bash
./repro_vanilla.sh /path/to/vanilla/bird /path/to/vanilla/birdcl
```
Observed output:
```text
b1         BGP        ---        down   16:56:20.337  BGP Error: Connection not synchronized
2026-12-30 16:56:20.337 <RMT> b1: Received: Administrative shutdown
2026-12-30 16:56:20.337 <INFO> b1: Disabled after Cease notification
```

## Minimal Fix
Replace `break;` at `proto/bgp/packets.c:4052` with `return 0;` (or `goto done;` exiting the `while` loop immediately after `bgp_error(conn, 1, 1, NULL, 0)`).
