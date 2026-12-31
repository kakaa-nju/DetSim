# BUG-06: `rpki_tx_hook()` Enters Permanent 100% CPU Infinite Loop on Any RPKI TCP Write Backpressure

- **Upstream Repository**: `CZ-NIC/bird` (`master`, commit `7372d1f27`, BIRD 2.20.0+)
- **Affected Files**: `proto/rpki/packets.c` (`rpki_fire_tx()` lines 1124–1131, `rpki_tx_hook()` lines 1134–1140)
- **Severity**: **Critical** — **Permanent 100% CPU infinite loop** freezing the entire single-threaded BIRD routing daemon. Because BIRD never returns to `io_loop()`, all BGP sessions time out (total routing outage), `birdc` hangs, and even `SIGTERM` is ignored — only `kill -9` can terminate BIRD.
- **Patch Independence**: Reproduced independently on **vanilla unmodified** `CZ-NIC/bird` `master` (`7372d1f27`, compiled without `-DDETSIM_ADAPT`).

---

## Root Cause

In `proto/rpki/packets.c:1124-1140`:

```c
static int
rpki_fire_tx(struct rpki_cache *cache)
{
  sock *sk = cache->tr_sock->sk;

  uint bytes_to_send = sk->tpos - sk->tbuf;
  DBG("Sending %u bytes", bytes_to_send);
  return sk_send(sk, bytes_to_send);
}

void
rpki_tx_hook(sock *sk)
{
  struct rpki_cache *cache = sk->data;

  while (rpki_fire_tx(cache) > 0)
    ;
}
```

Whenever an outbound RPKI PDU (`Reset Query`, `Serial Query`, or `Error`) hits transient TCP backpressure (`write()` returns `EAGAIN` or partial write), `sk_send()` returns `0` leaving `s->ttx != s->tpos`. When the socket later becomes writable (`POLLOUT`), `sysdep/unix/io.c:2222-2225` (`sk_write_noflush()`) runs:

1. `sk_maybe_write(s)` finishes writing the remaining bytes, calls `reset_tx_buffer(s)` (setting `s->tpos = s->tbuf`), and returns `1`.
2. `sk_write_noflush()` then invokes `s->tx_hook(s)` = `rpki_tx_hook(sk)`.
3. `rpki_fire_tx()` computes `bytes_to_send = sk->tpos - sk->tbuf` = **`0`** and calls `sk_send(sk, 0)` → `sk_maybe_write(sk)`.
4. In `sysdep/unix/io.c:1909-1927`, `sk_maybe_write()` executes 0 iterations of `while (s->ttx != s->tpos)`, calls `reset_tx_buffer(s)`, and **unconditionally returns `1`**.
5. Therefore `while (rpki_fire_tx(cache) > 0) ;` **spins forever**, permanently locking up the single-threaded BIRD daemon at 100% CPU.

---

## Independent Vanilla BIRD 2.x Reproduction

Run [`repro_vanilla.sh`](repro_vanilla.sh) on unmodified `CZ-NIC/bird` `master` (`7372d1f27`):

```text
Program received signal SIGTERM, Terminated.
Program received signal SIGINT, Interrupt.
#0  0x00005555555c37be in sk_maybe_write (s=0x555555659080) at sysdep/unix/io.c:1909
#1  0x00005555555b3124 in sk_send (len=<optimized out>, s=<optimized out>) at sysdep/unix/io.c:2014
#2  rpki_fire_tx (cache=0x555555658ec0) at proto/rpki/packets.c:1130
#3  rpki_tx_hook (sk=<optimized out>) at proto/rpki/packets.c:1138
#4  0x000055555556573d in sk_write_noflush (s=0x555555659080) at sysdep/unix/io.c:2225
#5  sk_write (s=0x555555659080) at sysdep/unix/io.c:2235
#6  io_loop () at sysdep/unix/io.c:2609
[repro_vanilla] SUCCESS: Vanilla unmodified BIRD 2.x permanently hung at 100% CPU in rpki_tx_hook()!
```

Full `gdb` log: [`vanilla_hang_gdb.log`](vanilla_hang_gdb.log).

---

## Automated Independent DetSim Discovery (`NP=2`, Cold Start, Zero `UserCheck` Plugin)

Run [`hunt_detsim.sh`](hunt_detsim.sh) (Node 0 = BIRD 2.x with `protocol rpki`, Node 1 = standard minimal RFC 8210 `rpki_rtr_server`, `NetworkFault.tcp_write_eagain: true`, `FaultBudget: 1`, `Search.step_timeout_ms: 250`, no `UserCheck` plugin and no warm-start script):

```text
[watchdog] Guest spin/infinite loop detected on node 0 (pid=2047225, rip=0x5555555d838a) after 250 ms without syscall
Guest spin/infinite loop detected on node 0 at sys_state 38a7ea906da5a7a6!
PCT_RESULT {"bug_depth":2,"depth":150,"interrupted":false,"runs":10,"seed":1,"steps":406,"unique_abstract":56,"unique_states":402,"violation":true}
[hunt_detsim] Resolved watchdog RIP (offset 0x8438a):
rpki_fire_tx
proto/rpki/packets.c:1130
```

---

## Suggested Minimal Upstream Fix

In `proto/rpki/packets.c`, `sk_write_noflush()` has already flushed the TX buffer before calling `tx_hook` (and `rpki` does not queue additional packets in `tx_hook`). Either guard `rpki_fire_tx()` with `if (!bytes_to_send) return 0;` or make `rpki_tx_hook()` a no-op / remove the `while (rpki_fire_tx(cache) > 0)` loop.
