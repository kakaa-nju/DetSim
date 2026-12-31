# BUG-04: Leaked `p->gr_timer` After LLGR Stale Timeout Tears Down Subsequent Healthy `BS_ESTABLISHED` BGP Session

- **Target**: Upstream `CZ-NIC/bird` `master` (`7372d1f27`, BIRD 2.20.0+, 2026-12-26)
- **Location**: `proto/bgp/bgp.c` — `bgp_graceful_restart_done()` (lines 1510–1522) and `bgp_conn_enter_established_state()` (lines 1275–1276)
- **Bug Class**: Multi-step distributed lifecycle / crash-restart + timer interleaving bug (**100% RFC 4724 / RFC 9494 compliant BGP messages, zero malformed packets**)
- **Status**: Confirmed unfixed on upstream `master`; caught deterministically in DetSim (`check_bird_np2.so`, `VIOLATION P5`) and independently reproduced on vanilla unmodified BIRD 2.x (`repro_vanilla.sh`).

## Root Cause

1. In `bgp_graceful_restart_done()` (`proto/bgp/bgp.c:1510-1522`):
   ```c
   void
   bgp_graceful_restart_done(struct bgp_channel *c)
   {
     struct bgp_proto *p = (void *) c->c.proto;

     ASSERT(c->gr_active);
     c->gr_active = 0;
     p->gr_active_num--;

     if (!p->gr_active_num)
       BGP_TRACE(D_EVENTS, "Neighbor graceful restart done");

     tm_stop(c->stale_timer);
     rt_refresh_end(c->c.table, &c->c);
   }
   ```
   When `p->gr_active_num` reaches `0`, `bgp_graceful_restart_done()` stops `c->stale_timer`, **but never stops `p->gr_timer`**.

2. In `bgp_conn_enter_established_state()` (`proto/bgp/bgp.c:1275-1276`):
   ```c
   if (p->gr_active_num)
     tm_stop(p->gr_timer);
   ```
   `tm_stop(p->gr_timer)` is guarded by `if (p->gr_active_num)`. If `p->gr_active_num` already dropped to `0` before the peer reconnected, `tm_stop(p->gr_timer)` is **skipped**, leaving `p->gr_timer` armed across the new healthy `BS_ESTABLISHED` session.

## Exact Multi-Step Interleaving Trigger (100% Compliant BGP)

Suppose `gr_time > llgr stale_time` (e.g., `graceful restart time 4; long lived stale time 2;`, completely valid per `bgp_postconfig()`):
1. **Session 1**: Establish with GR (4s) + LLGR (2s).
2. **Disconnect #1**: Peer disconnects -> BIRD enters GR (`p->gr_timer = 4s`, `c->gr_active = BGP_GRS_ACTIVE`, `p->gr_active_num = 1`).
3. **GR Timeout**: `p->gr_timer` fires -> `bgp_graceful_restart_timeout()` transitions channel to LLGR (`c->gr_active = BGP_GRS_LLGR`, starts `c->stale_timer = 2s`).
4. **Session 2 + Disconnect #2 before EoR**: Peer reconnects mid-LLGR with forwarding preserved, then disconnects again before sending `END-OF-RIB` -> `bgp_handle_graceful_restart()` (`case BGP_GRS_LLGR`) **re-arms `p->gr_timer = 4s`** while `c->stale_timer` (~1.5s left) continues ticking.
5. **LLGR Stale Timeout**: `c->stale_timer` expires **before** `p->gr_timer` -> `bgp_long_lived_stale_timeout()` calls `bgp_graceful_restart_done(c)` -> `p->gr_active_num` becomes `0`, **leaving `p->gr_timer` armed (~2s remaining)**.
6. **Session 3 (Healthy `BS_ESTABLISHED`)**: Peer reconnects cleanly (e.g. with LLGR disabled / GR-only fallback, so `p->llgr_ready = 0`). `bgp_conn_enter_established_state()` skips `tm_stop(p->gr_timer)` because `p->gr_active_num == 0`.
7. **Outage**: ~2s into healthy Session 3, the leaked `p->gr_timer` fires `bgp_graceful_restart_timeout()`, sees `!p->llgr_ready`, and calls **`bgp_stop(p, 0, NULL, 0)`**, **tearing down the completely healthy `BS_ESTABLISHED` BGP session**.

## Reproduction

### 1. Automated Discovery in DetSim (`guided` Novelty Search)
Using a warm-start prefix (`init_bug04.cmds`, stopping at Session 1 `BS_ESTABLISHED`), a generic stateless RFC 4724/9494 reactive peer (`../../clients/bgp_peer_bug04_hunt.c`, zero hardcoded disconnects or bug delays), bounded DetSim `CrashRestart` (`FaultBudget: 2`, `max_crashes: 2` on Node 1), DetSim's native `poll()` virtual-clock `Timeout` transitions, and an informative `abstract_state()` encoding `proto_state`, `outgoing_conn.state`, `incoming_conn.state`, `gr_ready`, `llgr_ready`, `gr_active_num`, `gr_timer_armed`, per-channel `channel_state`, `gr_active`, `stale_timer_armed`, `load_state`, and TCP connection count:
```bash
./hunt_detsim.sh
```
Observed output (~9.6s wall time):
```text
[check_bird] VIOLATION P5 (leaked_gr_timer_on_established) node=0 proto_state=PS_UP gr_active_num=0 gr_timer->expires=5001000 (must be 0)
User check failed at sys_state f2b2b6798b5d0fb4!
GUIDED_RESULT {"max_depth":100,"max_states":5000,"status":"violation","steps":6346,"unique_abstract":59,"unique_states":3808,"violation":true}
SEARCH_WORK {"transitions":6346}
```

### 2. Deterministic DetSim Reproduction
```bash
./repro_detsim.sh
```
Observed output:
```text
b1: BGP session established
b1: Neighbor graceful restart detected
b1: BGP session closed
b1: Neighbor graceful restart timeout
b1: BGP session established
b1: Neighbor graceful restart detected - already pending
b1: BGP session closed
b1: Long-lived stale timeout
b1: Neighbor graceful restart done
b1: BGP session established
[check_bird] VIOLATION P5 (leaked_gr_timer_on_established) node=0 proto_state=PS_UP gr_active_num=0 gr_timer->expires=9001000 (must be 0)
User check failed at sys_state 84e9b05c4030e754!
Reach illegal state.
```

### 2. Standalone Vanilla BIRD 2.x Reproduction (Unmodified `CZ-NIC/bird` `master` `7372d1f27`)
```bash
./repro_vanilla.sh /path/to/vanilla/bird /path/to/vanilla/birdcl
```
Observed output:
```text
2026-12-30 21:26:41.323 <TRACE> b1: Long-lived stale timeout
2026-12-30 21:26:41.323 <TRACE> b1: Neighbor graceful restart done
2026-12-30 21:26:42.123 <TRACE> b1: BGP session established
2026-12-30 21:26:44.124 <TRACE> b1: Neighbor graceful restart timeout
2026-12-30 21:26:44.124 <TRACE> b1: State changed to stop
2026-12-30 21:26:44.124 <TRACE> b1: BGP session closed
```

## Minimal Fix
In `bgp_graceful_restart_done()` (`proto/bgp/bgp.c:1518`), stop `p->gr_timer` when `p->gr_active_num` reaches `0`:
```c
  if (!p->gr_active_num)
  {
    BGP_TRACE(D_EVENTS, "Neighbor graceful restart done");
    tm_stop(p->gr_timer);
  }
```
(And unconditionally call `tm_stop(p->gr_timer);` in `bgp_conn_enter_established_state()`.)
