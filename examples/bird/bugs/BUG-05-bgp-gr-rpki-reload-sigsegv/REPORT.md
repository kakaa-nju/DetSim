# BUG-05: BGP Graceful Restart + RPKI ROA Auto-Reload Causes `SIGSEGV` Crash (`c->in_table == NULL`)

- **Upstream Repository**: `CZ-NIC/bird` (`master`, commit `7372d1f27`, BIRD 2.20.0+)
- **Affected Files**: `nest/proto.c` (`channel_set_state()` lines 677–696 and 717, `channel_do_flush()` line 631), `nest/rt-table.c` (`rt_reload_channel()` lines 3312–3319)
- **Severity**: **Critical** — Remote/timing-triggered **`SIGSEGV` crash** of the entire BIRD routing daemon in standard default non-debug release builds (and immediate `SIGABRT` on `--enable-debug` builds), using **100% compliant BGP and RPKI-RTR peers** and a **textbook production configuration**.
- **Patch Independence**: Reproduced independently on **vanilla unmodified** `CZ-NIC/bird` `master` (`7372d1f27`, compiled without `-DDETSIM_ADAPT` and without `--enable-debug`).

---

## Root Cause

Two interacting defects in `nest/proto.c` break channel lifecycle invariants when a BGP channel with RPKI ROA validation (`import table;` + `roa_check(r4, ...)` — where `rpki reload` and `graceful restart aware` are both **enabled by default** in BIRD 2.x) enters Graceful Restart:

1. **Missing ROA unsubscribe on `CS_UP -> CS_START` (`nest/proto.c:677-696`)**:
   - When a BGP peer disconnects and triggers Graceful Restart (`bgp_handle_graceful_restart()` → `proto_notify_state(&p->p, PS_START)` → `proto_pause_channels()` → `channel_set_state(c, CS_START)`), `case CS_START:` calls `channel_reset_import(c)` (which empties `c->in_table` and postpones `c->reload_event`), **but does NOT call `channel_roa_unsubscribe_all(c)`** (which is only called in `channel_do_flush()` on `CS_FLUSHING`).
   - Consequently, if any RPKI ROA update arrives in `r4` while the BGP channel is paused in `CS_START`, `rt_settle_timer()` invokes `channel_roa_in_changed()` (`nest/proto.c:315`) → `channel_request_reload(c)` → `bgp_reload_routes(c)` → `channel_schedule_reload(c)`.
   - This immediately violates 4 internal assertions (logging 4 `<BUG> Assertion failed` errors in release builds, or crashing immediately with `SIGABRT` in `--enable-debug` builds) **and enqueues `c->reload_event` onto `global_work_list` via `ev_schedule_work(c->reload_event)`**.

2. **Missing `channel_reset_import(c)` on `CS_START -> CS_FLUSHING` (`nest/proto.c:717`)**:
   - In `case CS_FLUSHING:`, BIRD guards `channel_reset_import(c)` with:
     ```c
     if (c->in_table && (cs == CS_UP))
       channel_reset_import(c);
     ```
   - Because the prior state is `CS_START` (not `CS_UP`), `channel_reset_import(c)` is **skipped**, so `ev_postpone(c->reload_event)` is **never called**.
   - `channel_do_flush(c)` (`nest/proto.c:631-632`) then sets `c->in_table = NULL; c->reload_event = NULL;`, leaving the allocated `reload_event` **still queued on `global_work_list`**.
   - When `bgp_stop(p)` runs (e.g., `p->gr_timer` expires in the same `timers_fire()` tick, or peer error/`SIGHUP` occurs before `global_work_list` drains) while `outgoing_conn` (or `incoming_conn`) is in `BS_OPENSENT`/`BS_OPENCONFIRM`, `bgp_graceful_close_conn()` schedules `conn->tx_ev` before `p->event` (`bgp_decision`). On the next `io_loop()` tick (`sysdep/unix/io.c:2490`), `conn->tx_ev` runs first and calls `bgp_conn_enter_idle_state()` → `ev_schedule(p->event)` (which removes `p->event` from `tmp_list`, deferring `bgp_down()`/`rfree(p->pool)` to the next tick).
   - Immediately on `sysdep/unix/io.c:2491`, `ev_run_list_limited(&global_work_list, WORK_EVENTS_MAX)` executes `channel_reload_loop(c)` → `rt_reload_channel(c)` (`nest/rt-table.c:3312`), which reads `struct rtable *tab = c->in_table` (`NULL`) and calls `FIB_ITERATE_INIT(fit, &tab->fib)` (`f = 0x30`), causing an **instant `SIGSEGV`**.

---

## Independent Vanilla BIRD 2.x Reproduction

Run [`repro_vanilla.sh`](repro_vanilla.sh) (compiles unmodified `CZ-NIC/bird` `7372d1f27` with default `./configure --with-protocols=bgp,rpki,static,pipe --disable-client`, no `-DDETSIM_ADAPT`, no `--enable-debug`):

```text
[repro_vanilla] Trying sig_after_close_ms=999...
[repro_vanilla] SUCCESS: Vanilla unmodified BIRD 2.x crashed with SIGSEGV (offset=999ms)!
2026-12-31 14:55:03.356 <BUG> Assertion 'c->channel_state == CS_UP' failed at nest/proto.c:780
2026-12-31 14:55:03.356 <BUG> Assertion 'p->conn && (p->route_refresh || c->c.in_table)' failed at proto/bgp/bgp.c:2292
2026-12-31 14:55:03.356 <BUG> Assertion 'c->channel_state == CS_UP' failed at nest/proto.c:517
2026-12-31 14:55:03.356 <BUG> Assertion 'c->channel_state == CS_UP' failed at nest/rt-table.c:3315
Program received signal SIGSEGV, Segmentation fault.
#0  fit_init (i=0x555555659348, f=0x30) at nest/rt-fib.c:520
#1  0x000055555558e383 in rt_reload_channel (c=0x555555659220) at nest/rt-table.c:3319
#2  channel_reload_loop (ptr=0x555555659220) at nest/proto.c:532
#3  0x0000555555565030 in ev_run (e=0x555555671d60) at lib/event.c:84
#4  ev_run_list_limited (l=<optimized out>, limit=<optimized out>) at lib/event.c:185
```

Full `gdb` log: [`vanilla_sigsegv_gdb.log`](vanilla_sigsegv_gdb.log).

---

## Automated DetSim Discovery (`NP=3`)

Run [`hunt_detsim.sh`](hunt_detsim.sh) (3-node DetSim cluster: Node 0 = BIRD 2.x BGP+RPKI router, Node 1 = compliant BGP GR peer, Node 2 = compliant RFC 8210 RPKI-RTR server; `DETSIM_SNAPSHOT_BACKEND=pages`, `guided 100 --max-states 3000`):

```text
[check_bird] VIOLATION P6 (stale_roa_subscription_during_gr_cs_start) node=0 ch=0x555555660010 ch_state=CS_START roa_subscriptions.head=0x555555678ce8 (not unsubscribed on GR)
User check failed at sys_state 3e5508f017d9ece3!
GUIDED_RESULT {"max_depth":100,"max_states":3000,"status":"violation","steps":5134,"unique_abstract":6,"unique_states":2324,"violation":true}
SEARCH_WORK {"transitions":5134}
```

---

## Suggested Minimal Upstream Fix

In `nest/proto.c` inside `channel_set_state()`:
1. In `case CS_START:` (when `cs == CS_UP`), call `channel_roa_unsubscribe_all(c);` (subscriptions are re-established automatically by `channel_do_up()` when the channel returns to `CS_UP`).
2. In `case CS_FLUSHING:`, call `channel_reset_import(c)` whenever `c->in_table` is non-NULL (regardless of whether `cs == CS_UP` or `cs == CS_START`), ensuring `c->reload_event` is always postponed before `channel_do_flush()` nulls `c->in_table`.
