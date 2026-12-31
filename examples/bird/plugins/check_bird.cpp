#include "guest.h"
#include "monitor.h"
#include "state.h"
#include "user_plugin.h"
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifndef NP
#define NP 2
#endif

// Grounded via `gdb ptype /o` on examples/bird/bird/bird (-O1 -gdwarf-4)
namespace bird_layout {
constexpr size_t PROTO_NEXT          = 0;
constexpr size_t PROTO_PROTO         = 16;
constexpr size_t PROTO_CHANNELS_HEAD = 56;
constexpr size_t PROTO_DISABLED      = 141;
constexpr size_t PROTO_STATE         = 143;

constexpr size_t BGP_GR_READY        = 386;
constexpr size_t BGP_LLGR_READY      = 387;
constexpr size_t BGP_GR_ACTIVE_NUM   = 388;
constexpr size_t BGP_CONN_PTR        = 408;
constexpr size_t BGP_OUT_CONN_BASE   = 416;
constexpr size_t BGP_OUT_CONN_STATE  = 432;
constexpr size_t BGP_IN_CONN_BASE    = 568;
constexpr size_t BGP_IN_CONN_STATE   = 584;
constexpr size_t BGP_GR_TIMER_PTR    = 904;

constexpr size_t TIMER_EXPIRES       = 40;

constexpr size_t CONN_REMOTE_CAPS    = 56;
constexpr size_t CONN_NOTIFY_CODE    = 116;
constexpr size_t CONN_NOTIFY_SUBCODE = 120;

constexpr size_t CAPS_AF_COUNT       = 32;
constexpr size_t CAPS_AF_DATA        = 36;
constexpr size_t AF_CAPS_SIZE        = 16;
constexpr size_t AF_CAPS_ADD_PATH    = 14;

constexpr size_t CHAN_NEXT           = 0;
constexpr size_t CHAN_TABLE          = 56;
constexpr size_t CHAN_IMP_ROUTES     = 168;
constexpr size_t CHAN_FILT_ROUTES    = 172;
constexpr size_t CHAN_DISABLED       = 258;
constexpr size_t CHAN_STATE          = 260;
constexpr size_t CHAN_IN_TABLE       = 280;
constexpr size_t CHAN_RELOAD_EVENT   = 288;
constexpr size_t CHAN_ROA_SUBS_HEAD  = 360;
constexpr size_t BGP_CHAN_GR_ACTIVE   = 550;
constexpr size_t BGP_CHAN_STALE_TIMER = 552;
constexpr size_t BGP_CHAN_LOAD_STATE  = 567;

constexpr size_t EVENT_HOOK          = 24;
constexpr size_t EVENT_DATA          = 32;
constexpr size_t EVENT_NODE_NEXT     = 40;

constexpr size_t RPKI_CACHE_PTR      = 304;
constexpr size_t RPKI_CACHE_STATE    = 24;
constexpr size_t RPKI_CACHE_SERIAL   = 36;

constexpr size_t RTABLE_RT_COUNT     = 176;
constexpr size_t RTABLE_PRUNE_STATE  = 332;

constexpr uint8_t BS_ESTABLISHED     = 5;
constexpr uint8_t CS_START           = 1;
constexpr uint8_t CS_UP              = 2;
constexpr uint8_t CS_FLUSHING        = 3;
constexpr uint8_t BFS_NONE           = 0;
} // namespace bird_layout

static inline bool safe_ptr(uint64_t addr) {
  return addr >= 0x10000ULL && addr < 0x0000800000000000ULL && (addr & 7ULL) == 0;
}

template <typename T>
static inline bool read_val(int node, uint64_t addr, T &out) {
  if (!safe_ptr(addr & ~7ULL)) return false;
  int pid = ptmc_state.pids[node];
  if (pid <= 0) return false;
  return guest_read_exact(pid, reinterpret_cast<const void *>(addr), &out, sizeof(T));
}

// P1: incoming_conn and outgoing_conn must never both be BS_ESTABLISHED.
static int check_no_dual_established(int node, uint64_t bp) {
  uint8_t out_st = 0, in_st = 0;
  if (!read_val(node, bp + bird_layout::BGP_OUT_CONN_STATE, out_st)) return 0;
  if (!read_val(node, bp + bird_layout::BGP_IN_CONN_STATE, in_st)) return 0;
  if (out_st == bird_layout::BS_ESTABLISHED && in_st == bird_layout::BS_ESTABLISHED) {
    fprintf(stderr, "[check_bird] VIOLATION P1 (dual_established) node=%d bp=0x%lx\n",
            node, (unsigned long)bp);
    return 1;
  }
  return 0;
}

// P2: p->gr_active_num must equal the count of channels with c->gr_active != 0.
// P3: When a BGP channel has import table (in_table != NULL) and is settled
//     (CS_UP, gr_active == 0, load_state == BFS_NONE, table->prune_state == 0),
//     in_table->rt_count must equal stats.imp_routes + stats.filt_routes
//     (no stale ghost routes leaked in Adj-RIB-In after Graceful Restart).
static int check_bgp_channels(int node, uint64_t bp) {
  uint8_t gr_active_num = 0;
  if (!read_val(node, bp + bird_layout::BGP_GR_ACTIVE_NUM, gr_active_num)) return 0;

  uint64_t ch = 0;
  if (!read_val(node, bp + bird_layout::PROTO_CHANNELS_HEAD, ch)) return 0;

  int counted_gr = 0;
  int hops = 0;
  while (safe_ptr(ch) && hops++ < 16) {
    uint64_t next = 0;
    if (!read_val(node, ch + bird_layout::CHAN_NEXT, next)) break;
    if (!safe_ptr(next)) break; // BIRD list tail sentinel has next == NULL

    uint8_t disabled = 0, ch_state = 0, gr_active = 0, load_state = 0;
    read_val(node, ch + bird_layout::CHAN_DISABLED, disabled);
    read_val(node, ch + bird_layout::CHAN_STATE, ch_state);
    read_val(node, ch + bird_layout::BGP_CHAN_GR_ACTIVE, gr_active);
    read_val(node, ch + bird_layout::BGP_CHAN_LOAD_STATE, load_state);

    if (gr_active != 0) counted_gr++;

    uint64_t in_tbl = 0, main_tbl = 0;
    if (read_val(node, ch + bird_layout::CHAN_IN_TABLE, in_tbl) && safe_ptr(in_tbl) &&
        read_val(node, ch + bird_layout::CHAN_TABLE, main_tbl) && safe_ptr(main_tbl)) {
      uint32_t in_cnt = 0, imp_cnt = 0, filt_cnt = 0;
      uint8_t prune_st = 0;
      if (read_val(node, in_tbl + bird_layout::RTABLE_RT_COUNT, in_cnt) &&
          read_val(node, main_tbl + bird_layout::RTABLE_PRUNE_STATE, prune_st) &&
          read_val(node, ch + bird_layout::CHAN_IMP_ROUTES, imp_cnt) &&
          read_val(node, ch + bird_layout::CHAN_FILT_ROUTES, filt_cnt)) {
        if (!disabled && ch_state == bird_layout::CS_UP &&
            gr_active == 0 && load_state == bird_layout::BFS_NONE && prune_st == 0) {
          if (in_cnt != imp_cnt + filt_cnt) {
            fprintf(stderr,
                    "[check_bird] VIOLATION P3 (in_table_stale_ghost) node=%d "
                    "in_table.rt_count=%u != imp_routes(%u)+filt_routes(%u)\n",
                    node, in_cnt, imp_cnt, filt_cnt);
            return 1;
          }
        } else if (!disabled && gr_active == 0 && in_cnt > 0 && imp_cnt == 0 && filt_cnt == 0) {
          fprintf(stderr,
                  "[check_bird] VIOLATION P3b (in_table_stale_ghost) node=%d "
                  "ch_state=%u load_state=%u prune_st=%u in_table.rt_count=%u != imp(%u)+filt(%u)\n",
                  node, ch_state, load_state, prune_st, in_cnt, imp_cnt, filt_cnt);
          return 1;
        }
      }
    }

    ch = next;
  }

  uint8_t proto_st = 0;
  read_val(node, bp + bird_layout::PROTO_STATE, proto_st);
  if ((proto_st == 1 /* PS_START */ || proto_st == 2 /* PS_UP */) &&
      counted_gr != (int)gr_active_num) {
    fprintf(stderr,
            "[check_bird] VIOLATION P2 (gr_active_num_mismatch) node=%d "
            "gr_active_num=%u counted=%d\n",
            node, gr_active_num, counted_gr);
    return 1;
  }
  return 0;
}

// P3: RFC 7911 §4 — ADD-PATH Send/Receive value in remote_caps must be in {0,1,2,3}.
//     An unknown/invalid value (> 3) must be ignored, never stored/applied.
static int check_valid_addpath_caps(int node, uint64_t bp) {
  const uint64_t conns[2] = {
      bp + bird_layout::BGP_OUT_CONN_BASE,
      bp + bird_layout::BGP_IN_CONN_BASE,
  };
  for (int ci = 0; ci < 2; ++ci) {
    uint64_t rcaps = 0;
    if (!read_val(node, conns[ci] + bird_layout::CONN_REMOTE_CAPS, rcaps) || !safe_ptr(rcaps))
      continue;
    uint16_t af_count = 0;
    if (!read_val(node, rcaps + bird_layout::CAPS_AF_COUNT, af_count) || af_count > 32)
      continue;
    for (uint16_t k = 0; k < af_count; ++k) {
      uint8_t ap = 0;
      uint64_t addr = rcaps + bird_layout::CAPS_AF_DATA +
                      (uint64_t)k * bird_layout::AF_CAPS_SIZE +
                      bird_layout::AF_CAPS_ADD_PATH;
      if (read_val(node, addr, ap) && ap > 3) {
        fprintf(stderr,
                "[check_bird] VIOLATION P3 (invalid_addpath_cap_applied) node=%d "
                "conn=%d af_idx=%u remote_caps.add_path=%u (must be <= 3 per RFC 7911)\n",
                node, ci, k, ap);
        return 1;
      }
    }
  }
  return 0;
}

// P4: RFC 4271 §6.1 — A corrupted BGP marker (Connection Not Synchronized, code=1 subcode=1)
//     must NOT fall through into bgp_rx_packet() to overwrite notify_code/subcode or
//     disable the protocol via a spoofed Cease NOTIFICATION.
static int check_marker_error_integrity(int node, uint64_t bp) {
  uint8_t disabled = 0;
  if (!read_val(node, bp + bird_layout::PROTO_DISABLED, disabled)) return 0;
  const uint64_t conns[2] = {
      bp + bird_layout::BGP_OUT_CONN_BASE,
      bp + bird_layout::BGP_IN_CONN_BASE,
  };
  for (int ci = 0; ci < 2; ++ci) {
    int32_t code = 0, subcode = 0;
    if (!read_val(node, conns[ci] + bird_layout::CONN_NOTIFY_CODE, code)) continue;
    if (!read_val(node, conns[ci] + bird_layout::CONN_NOTIFY_SUBCODE, subcode)) continue;
    if (disabled && code == 6 && subcode == 2) {
      fprintf(stderr,
              "[check_bird] VIOLATION P4 (protocol_disabled_after_rx_notification) node=%d "
              "conn=%d proto.disabled=1 notify=(%d,%d)\n",
              node, ci, code, subcode);
      return 1;
    }
    if (code == 5 && subcode == 0) {
      fprintf(stderr,
              "[check_bird] VIOLATION P4 (fsm_error_subcode0_from_bs_close) node=%d "
              "conn=%d notify=(%d,%d) (post-close fall-through in bgp_rx)\n",
              node, ci, code, subcode);
      return 1;
    }
  }
  return 0;
}

// P5: When a BGP protocol is UP (BS_ESTABLISHED) and gr_active_num == 0,
//     p->gr_timer must NOT remain armed (expires == 0). Otherwise a leaked
//     gr_timer from a prior LLGR cycle fires and tears down the live session.
static int check_no_leaked_gr_timer(int node, uint64_t bp) {
  uint8_t proto_st = 0, gr_active_num = 0;
  if (!read_val(node, bp + bird_layout::PROTO_STATE, proto_st)) return 0;
  if (!read_val(node, bp + bird_layout::BGP_GR_ACTIVE_NUM, gr_active_num)) return 0;
  if (proto_st != 2 /* PS_UP */ || gr_active_num != 0) return 0;

  uint64_t gr_timer = 0;
  if (!read_val(node, bp + bird_layout::BGP_GR_TIMER_PTR, gr_timer) || !safe_ptr(gr_timer))
    return 0;
  int64_t expires = 0;
  if (!read_val(node, gr_timer + bird_layout::TIMER_EXPIRES, expires)) return 0;
  if (expires != 0) {
    fprintf(stderr,
            "[check_bird] VIOLATION P5 (leaked_gr_timer_on_established) node=%d "
            "proto_state=PS_UP gr_active_num=0 gr_timer->expires=%lld (must be 0)\n",
            node, (long long)expires);
    return 1;
  }
  return 0;
}

// P6: A BGP channel paused in Graceful Restart (CS_START) must NOT have an active
//     reload_event scheduled (triggered by stale RPKI ROA subscription not unsubscribed
//     on CS_UP -> CS_START). Furthermore, global_work_list must never contain a queued
//     channel_reload_loop event whose channel has c->in_table == NULL (imminent SIGSEGV).
static int check_no_paused_channel_roa_reload(int node, uint64_t bp) {
  uint64_t ch = 0;
  if (!read_val(node, bp + bird_layout::PROTO_CHANNELS_HEAD, ch)) return 0;

  int hops = 0;
  while (safe_ptr(ch) && hops++ < 16) {
    uint64_t next = 0;
    if (!read_val(node, ch + bird_layout::CHAN_NEXT, next)) break;
    if (!safe_ptr(next)) break;

    uint8_t ch_state = 0;
    uint64_t rel_ev = 0;
    read_val(node, ch + bird_layout::CHAN_STATE, ch_state);
    read_val(node, ch + bird_layout::CHAN_RELOAD_EVENT, rel_ev);

    if (ch_state == bird_layout::CS_START && safe_ptr(rel_ev)) {
      uint64_t ev_next = 0;
      if (read_val(node, rel_ev + bird_layout::EVENT_NODE_NEXT, ev_next) && ev_next != 0) {
        fprintf(stderr,
                "[check_bird] VIOLATION P6 (roa_reload_scheduled_during_gr_cs_start) node=%d "
                "ch=0x%lx ch_state=CS_START reload_event=0x%lx is active on global_work_list\n",
                node, (unsigned long)ch, (unsigned long)rel_ev);
        return 1;
      }
      uint64_t roa_head = 0;
      if (read_val(node, ch + bird_layout::CHAN_ROA_SUBS_HEAD, roa_head) &&
          safe_ptr(roa_head) && roa_head != (ch + bird_layout::CHAN_ROA_SUBS_HEAD + 8)) {
        fprintf(stderr,
                "[check_bird] VIOLATION P6 (stale_roa_subscription_during_gr_cs_start) node=%d "
                "ch=0x%lx ch_state=CS_START roa_subscriptions.head=0x%lx (not unsubscribed on GR)\n",
                node, (unsigned long)ch, (unsigned long)roa_head);
        return 1;
      }
    }
    ch = next;
  }

  // P6b: scan global_work_list for any channel_reload_loop event with c->in_table == NULL
  uint64_t wl_addr = get_var_addr("global_work_list");
  uint64_t crl_addr = get_var_addr("channel_reload_loop");
  if (safe_ptr(wl_addr) && crl_addr != 0) {
    uint64_t n = 0;
    if (read_val(node, wl_addr, n)) {
      int whops = 0;
      while (safe_ptr(n) && whops++ < 32) {
        uint64_t n_next = 0;
        if (!read_val(node, n + 0, n_next)) break;
        if (!safe_ptr(n_next)) break;
        // node n is at offset EVENT_NODE_NEXT (40) inside struct event
        uint64_t ev = n - bird_layout::EVENT_NODE_NEXT;
        uint64_t hook = 0, data = 0;
        if (read_val(node, ev + bird_layout::EVENT_HOOK, hook) && hook == crl_addr &&
            read_val(node, ev + bird_layout::EVENT_DATA, data) && safe_ptr(data)) {
          uint64_t in_tbl = 0;
          if (read_val(node, data + bird_layout::CHAN_IN_TABLE, in_tbl) && in_tbl == 0) {
            fprintf(stderr,
                    "[check_bird] VIOLATION P6b (dangling_reload_event_null_in_table_sigsegv_imminent) "
                    "node=%d ev=0x%lx ch=0x%lx in_table=NULL\n",
                    node, (unsigned long)ev, (unsigned long)data);
            return 1;
          }
        }
        n = n_next;
      }
    }
  }
  return 0;
}

extern "C" int check(void) {
  int result = 0;
  for (int node = 0; node < NP; ++node) {
    uint64_t list_addr = get_var_addr("proto_list");
    uint64_t bgp_proto_sym = get_var_addr("proto_bgp");
    if (!safe_ptr(list_addr) || !safe_ptr(bgp_proto_sym)) continue;

    uint64_t p = 0;
    if (!read_val(node, list_addr, p)) continue;

    int hops = 0;
    while (safe_ptr(p) && hops++ < 32) {
      uint64_t next = 0;
      if (!read_val(node, p + bird_layout::PROTO_NEXT, next)) break;
      if (!safe_ptr(next)) break; // BIRD list tail sentinel

      uint64_t proto_cls = 0;
      if (read_val(node, p + bird_layout::PROTO_PROTO, proto_cls) &&
          proto_cls == bgp_proto_sym) {
        result |= check_no_dual_established(node, p);
        result |= check_bgp_channels(node, p);
        result |= check_valid_addpath_caps(node, p);
        result |= check_marker_error_integrity(node, p);
        result |= check_no_leaked_gr_timer(node, p);
        result |= check_no_paused_channel_roa_reload(node, p);
      }
      p = next;
    }
  }
  return result;
}

extern "C" uint64_t abstract_state(void) {
  uint64_t h = 1469598103934665603ULL;
  auto mix = [&](uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  for (int node = 0; node < NP; ++node) {
    mix(static_cast<uint64_t>(node) + 1ULL);
    const size_t tcp_cnt = ptmc_state.sock_states[node].tcp_connections().size();
    const uint8_t tcp_bucket = tcp_cnt >= 2 ? 2 : static_cast<uint8_t>(tcp_cnt);
    const uint64_t drop_mask = ptmc_state.running_state.net_drop_mask[node];
    mix((static_cast<uint64_t>(tcp_bucket) << 32) ^ drop_mask);

    uint64_t list_addr = get_var_addr("proto_list");
    uint64_t bgp_proto_sym = get_var_addr("proto_bgp");
    if (!safe_ptr(list_addr) || !safe_ptr(bgp_proto_sym)) continue;
    uint64_t p = 0;
    if (!read_val(node, list_addr, p)) continue;
    int hops = 0;
    while (safe_ptr(p) && hops++ < 32) {
      uint64_t next = 0;
      if (!read_val(node, p + bird_layout::PROTO_NEXT, next)) break;
      if (!safe_ptr(next)) break;
      uint64_t proto_cls = 0;
      uint64_t rpki_proto_sym = get_var_addr("proto_rpki");
      if (read_val(node, p + bird_layout::PROTO_PROTO, proto_cls) &&
          safe_ptr(rpki_proto_sym) && proto_cls == rpki_proto_sym) {
        uint8_t pst = 0;
        read_val(node, p + bird_layout::PROTO_STATE, pst);
        uint64_t cache_ptr = 0;
        uint32_t cstate = 0, cserial = 0;
        if (read_val(node, p + bird_layout::RPKI_CACHE_PTR, cache_ptr) && safe_ptr(cache_ptr)) {
          read_val(node, cache_ptr + bird_layout::RPKI_CACHE_STATE, cstate);
          read_val(node, cache_ptr + bird_layout::RPKI_CACHE_SERIAL, cserial);
        }
        mix(0x52504b49ULL ^ ((uint64_t)pst << 40) ^ ((uint64_t)cstate << 32) ^ (uint64_t)cserial);
      }
      if (read_val(node, p + bird_layout::PROTO_PROTO, proto_cls) &&
          proto_cls == bgp_proto_sym) {
        uint8_t pst = 0, out_st = 0, in_st = 0, gr_rdy = 0, llgr_rdy = 0, gr_num = 0;
        read_val(node, p + bird_layout::PROTO_STATE, pst);
        read_val(node, p + bird_layout::BGP_OUT_CONN_STATE, out_st);
        read_val(node, p + bird_layout::BGP_IN_CONN_STATE, in_st);
        read_val(node, p + bird_layout::BGP_GR_READY, gr_rdy);
        read_val(node, p + bird_layout::BGP_LLGR_READY, llgr_rdy);
        read_val(node, p + bird_layout::BGP_GR_ACTIVE_NUM, gr_num);

        uint8_t gr_timer_armed = 0;
        uint64_t gr_timer = 0;
        if (read_val(node, p + bird_layout::BGP_GR_TIMER_PTR, gr_timer) && safe_ptr(gr_timer)) {
          int64_t expires = 0;
          if (read_val(node, gr_timer + bird_layout::TIMER_EXPIRES, expires) && expires != 0)
            gr_timer_armed = 1;
        }

        uint64_t proto_word =
            ((uint64_t)pst << 48) |
            ((uint64_t)out_st << 40) |
            ((uint64_t)in_st << 32) |
            ((uint64_t)(gr_rdy ? 1 : 0) << 24) |
            ((uint64_t)(llgr_rdy ? 1 : 0) << 16) |
            ((uint64_t)gr_num << 8) |
            (uint64_t)gr_timer_armed;
        mix(proto_word);

        uint64_t ch = 0;
        if (read_val(node, p + bird_layout::PROTO_CHANNELS_HEAD, ch)) {
          int ch_hops = 0;
          while (safe_ptr(ch) && ch_hops++ < 16) {
            uint64_t ch_next = 0;
            if (!read_val(node, ch + bird_layout::CHAN_NEXT, ch_next)) break;
            if (!safe_ptr(ch_next)) break;

            uint8_t disabled = 0, ch_state = 0, gr_active = 0, load_state = 0;
            read_val(node, ch + bird_layout::CHAN_DISABLED, disabled);
            read_val(node, ch + bird_layout::CHAN_STATE, ch_state);
            read_val(node, ch + bird_layout::BGP_CHAN_GR_ACTIVE, gr_active);
            read_val(node, ch + bird_layout::BGP_CHAN_LOAD_STATE, load_state);

            uint8_t stale_timer_armed = 0;
            uint64_t stale_timer = 0;
            if (read_val(node, ch + bird_layout::BGP_CHAN_STALE_TIMER, stale_timer) &&
                safe_ptr(stale_timer)) {
              int64_t st_exp = 0;
              if (read_val(node, stale_timer + bird_layout::TIMER_EXPIRES, st_exp) && st_exp != 0)
                stale_timer_armed = 1;
            }

            uint64_t chan_word =
                ((uint64_t)(disabled ? 1 : 0) << 32) |
                ((uint64_t)ch_state << 24) |
                ((uint64_t)gr_active << 16) |
                ((uint64_t)load_state << 8) |
                (uint64_t)stale_timer_armed;
            mix(chan_word);

            ch = ch_next;
          }
        }
      }
      p = next;
    }
  }
  return h;
}
