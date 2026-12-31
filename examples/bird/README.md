# BIRD 2.x (BGP) as a DetSim SUT

This directory adapts **BIRD 2.x** (forked from `CZ-NIC/bird` `master`, BIRD 2.20.0+ commit `7372d1f27`, branch `feat/detsim-adapt` on `kakaa-nju/bird`) into a verified DetSim system under test, and documents **two genuine new bugs** discovered in upstream BIRD 2.x `proto/bgp/packets.c`.

## Generic DetSim Extensions (`feat/bird2-support`)

All DetSim extensions are general-purpose POSIX/Linux emulations (zero BIRD-specific logic):
- **`src/subsys/net/sockstate.{h,cpp}`**: Added generic `setsockopt`/`getsockopt` and `Socket::serialize()` support for `SOL_SOCKET` (`SO_REUSEPORT`, `SO_DONTROUTE`, `SO_BROADCAST`, `SO_RCVBUF`, `SO_SNDBUF`, `SO_BINDTODEVICE`) and `IPPROTO_IP` (`IP_TTL`, `IP_TOS`, `IP_MINTTL`).
- **`src/subsys/process/process_state.cpp`**: Added generic `prctl(PR_SET_THP_DISABLE)` and `prctl(PR_GET_THP_DISABLE)`.
- **`src/core/engine/pending_syscall.cpp`**: Allow additional fds becoming ready before a `PendingPhase::Ready` `poll`/`pselect6` completes (`materialized > 0` updates `info.rval`; only `materialized == 0` throws).
- **`src/subsys/net/sockstate.cpp` & `src/subsys/pending_io.cpp`**: Enforce finite TCP buffer capacity (`min(sndbuf, rcvbuf)`, inheriting listener `SO_RCVBUF`/`SO_SNDBUF` on `accept()`), returning natural partial writes / `-EAGAIN` and clearing/restoring `EPOLLOUT` on peer drain; plus opt-in generic `NetworkFault.tcp_write_eagain` POSIX non-blocking TCP write `-EAGAIN` choice under `FaultBudget`.
- **`src/core/engine/exec_engine.cpp`, `src/core/proc_status.h`, `src/core/state/state_transition.cpp`**: Added generic guest user-space spin/infinite-loop watchdog (`StepTimeoutMs` / `Search.step_timeout_ms`), stopping spinning tracees via `SIGSTOP`, logging `rip`, marking `dstatus_hung()`, and reporting a property violation automatically.
- **`tests/sockopt_prctl/` & `tests/tcp_backpressure_watchdog/`**: Unit tests verifying all newly added socket/prctl options, finite TCP buffer backpressure/`POLLOUT` wakeup, and guest spin watchdog.

## Minimal, Logic-Preserving BIRD 2.x Patch (`patches/0001-detsim-adapt.patch`)

100% of `proto/bgp/*`, `nest/*`, `filter/*`, and `lib/*` are untouched. Only 65 lines across 3 `sysdep/unix/` files are guarded under `#ifdef DETSIM_ADAPT`:
- `sysdep/unix/main.c`: `-s none` skips `AF_UNIX` control socket (`test_old_bird`/`cli_init_unix`); `-I <name>:<ip>/<pxlen>` registers a static virtual IPv4 interface via BIRD's standard `if_update()`/`ifa_update()` without `AF_NETLINK`.
- `sysdep/unix/log.c`: skips `openlog()`/`closelog()` (`/dev/log` `AF_UNIX`).
- `sysdep/unix/krt.c`: guards `!kif_proto` in `kif_get_iface_config()` when `protocol device` is omitted.

## Verified Gates

- **Gate G1 (`configs/ebgp_2node/`, `NP=2`)**: Two BIRD 2.x nodes (`192.168.0.1` AS 65001, `192.168.0.2` AS 65002) reach `BGP session established`, exchange `OPEN`/`KEEPALIVE`/`UPDATE`/`END-OF-RIB`, and install each other's prefixes (`10.1.0.0/24`, `10.2.0.0/24`) in `master4`.
- **Gate G2 (`configs/ebgp_3node/`, `NP=3`)**: Full-mesh 3-node eBGP + Graceful Restart + ADD-PATH converges with all sessions `Established` and `END-OF-RIB` exchanged.
- **Gate G3 (`configs/ebgp_3node/ebgp_3node_hunt.json`, `NP=3`, `DETSIM_SNAPSHOT_BACKEND=pages`)**:
  - `guided 20 --max-states 80`: 80 unique states / 151 steps, 0 violations.
  - `pct 20 2 5`: 154 unique states / 100 steps, 0 violations.

## Newly Discovered Bugs in Upstream `CZ-NIC/bird` `master` (`7372d1f27`)

Both bugs were caught deterministically inside DetSim by `plugins/check_bird_np2.so` and independently reproduced on **vanilla unmodified** `CZ-NIC/bird` `master` (`7372d1f27`, compiled without `-DDETSIM_ADAPT`):

1. **[BUG-01](bugs/BUG-01-bgp-rx-marker-fallthrough/REPORT.md)** (`proto/bgp/packets.c:4048-4064`, `bgp_rx()`):
   - Broken `break;` on invalid BGP marker exits only the inner `for (i=0; i<16; i++)` loop and falls through into `bgp_rx_packet()` on the corrupted, already-`BS_CLOSE` frame — overwriting RFC 4271 `NOTIFICATION(1,1)` with `(1,2)`/`(5,0)` and allowing a corrupted non-`0xff` frame with `type=3` (`Cease/Admin Shutdown`) to **permanently disable** the BGP protocol (`Disabled after Cease notification`).
2. **[BUG-02](bugs/BUG-02-bgp-addpath-cap-fallthrough/REPORT.md)** (`proto/bgp/packets.c:601-619`, `bgp_read_capabilities()`):
   - Broken `break;` in the ADD-PATH capability (RFC 7911, code 69) validation loop exits only the validation `for` loop and falls through into the application loop — unconditionally writing unknown/invalid Send/Receive values (e.g. `0xFF`) into `ac->add_path` and enabling ADD-PATH TX/RX despite logging `"Got ADD-PATH capability with unknown value 255, ignoring"`.
3. **[BUG-04](bugs/BUG-04-llgr-leaked-gr-timer-session-kill/REPORT.md)** (`proto/bgp/bgp.c:1275, 1510-1522`, `bgp_graceful_restart_done()` + `bgp_conn_enter_established_state()`) — **Multi-step Compliant-Peer Crash-Restart & Timer Interleaving Bug**:
   - Using 100% RFC 4724 / RFC 9494 compliant BGP messages (zero malformed packets), a double-restart during LLGR where `c->stale_timer` expires before `p->gr_timer` drops `p->gr_active_num` to `0` without stopping `p->gr_timer`. When Session 3 establishes (`p->gr_active_num == 0`), `bgp_conn_enter_established_state()` skips `tm_stop(p->gr_timer)`, leaving `p->gr_timer` armed on the healthy `BS_ESTABLISHED` session — which fires seconds later and calls `bgp_stop(p, 0, NULL, 0)`, tearing down the live healthy BGP session.
   - **Automated Discovery (`bugs/BUG-04-llgr-leaked-gr-timer-session-kill/hunt_detsim.sh`)**: DetSim's `guided 100 --max-states 5000` from a Session 1 `BS_ESTABLISHED` warm-start (`init_bug04.cmds`) with `CrashRestart` (`FaultBudget: 2`) and upgraded `abstract_state()` automatically discovers `VIOLATION P5` in **9.6s** (`steps: 6346`, `unique_states: 3808`, `unique_abstract: 59`, `"violation":true`).
4. **[BUG-05](bugs/BUG-05-bgp-gr-rpki-reload-sigsegv/REPORT.md)** (`nest/proto.c:677-696,717` + `nest/rt-table.c:3319`) — **BGP Graceful Restart + RPKI ROA Auto-Reload `SIGSEGV` Crash**:
   - In a textbook production config (`graceful restart aware` [default] + `import table` + `roa_check(r4, ...)` [`rpki reload` default]) with 100% compliant BGP and RPKI-RTR peers, `channel_set_state(CS_START)` forgets to call `channel_roa_unsubscribe_all(c)`. A normal RPKI ROA update during GR fires 4 `<BUG> Assertion failed` errors (`SIGABRT` in debug builds) and enqueues `c->reload_event` on `global_work_list`. On `CS_START -> CS_FLUSHING`, `channel_set_state()` skips `channel_reset_import(c)` (guarded by `cs == CS_UP`), leaving `c->reload_event` queued while `channel_do_flush()` nulls `c->in_table`. On the next `io_loop()` tick, `rt_reload_channel()` dereferences `NULL->fib` (`f=0x30`), **crashing vanilla non-debug BIRD 2.20.0 with `SIGSEGV`**.
   - **Automated Discovery (`bugs/BUG-05-bgp-gr-rpki-reload-sigsegv/hunt_detsim.sh`)**: DetSim's `NP=3` `guided 100 --max-states 3000` automatically discovers `VIOLATION P6` (`steps: 5134`, `unique_states: 2324`, `"violation":true`).
5. **[BUG-06](bugs/BUG-06-rpki-tx-hook-infinite-loop/REPORT.md)** (`proto/rpki/packets.c:1124-1140`) — **`rpki_tx_hook()` 100% CPU Permanent Daemon Freeze**:
   - After any transient `EAGAIN`/partial write on an RPKI TCP socket, `sk_write_noflush()` flushes the buffer (`tpos = tbuf`) and calls `rpki_tx_hook()`, which loops `while (rpki_fire_tx(cache) > 0);` calling `sk_send(sk, 0)` → `sk_maybe_write()` returning `1` forever. The single-threaded BIRD daemon hangs permanently at 100% CPU, ignoring `SIGTERM` (reproduced with live `gdb` backtrace on vanilla unmodified BIRD 2.20.0).
   - **Automated Discovery (`bugs/BUG-06-rpki-tx-hook-infinite-loop/hunt_detsim.sh`)**: DetSim's `NP=2` `pct 150 2 10` from cold start (zero `UserCheck` plugin, zero warm-start script, generic `tcp_write_eagain: true` + `step_timeout_ms: 250`) independently discovers the infinite loop in **406 steps** (`unique_states: 402`, `"violation":true`, watchdog `rip` resolved to `rpki_fire_tx` at `proto/rpki/packets.c:1130`).
