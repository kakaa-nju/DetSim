# BUG-02: `bgp_read_capabilities()` ADD-PATH Validation `break;` Fall-Through Applies Unknown Capability Values

- **Target**: Upstream `CZ-NIC/bird` `master` (`7372d1f27`, BIRD 2.20.0+, 2026-12-26)
- **Location**: `proto/bgp/packets.c:601-619` (`bgp_read_capabilities()`, `case 69`)
- **Status**: Confirmed unfixed on upstream `master`; reproduced both deterministically in DetSim (`check_bird_np2.so`, `VIOLATION P3`) and on vanilla unmodified BIRD 2.x (`repro_vanilla.sh`).

## Root Cause

In `bgp_read_capabilities()` (`proto/bgp/packets.c:601-619`):
```c
    case 69: /* ADD-PATH capability, RFC 7911 */
      if (cl % 4)
        goto err;

      for (i = 0; i < cl; i += 4)
      {
        byte val = pos[2+i+3];
        if (!val || (val > BGP_ADD_PATH_FULL))
        {
          log(L_WARN "%s: Got ADD-PATH capability with unknown value %u, ignoring",
              p->p.name, val);
          break; // BUG: breaks out of validation `for` loop, NOT `case 69`!
        }
      }

      for (i = 0; i < cl; i += 4)
      {
        af = get_af3(pos+2+i);
        ac = bgp_get_af_caps(&caps, af);
        ac->add_path = pos[2+i+3]; // STILL APPLIED despite logging "ignoring"!
      }
      break;
```

Per RFC 7911 §4, if any Send/Receive value other than `1`, `2`, or `3` is received in an ADD-PATH capability, the capability MUST be ignored. BIRD detects the invalid value and logs `"Got ADD-PATH capability with unknown value %u, ignoring"`, but `break;` only exits the validation `for` loop and falls straight through into the second `for` loop, unconditionally writing the invalid byte (e.g., `0xFF`, `0x05`, `0x07`) into `ac->add_path`.

Because `bgp_conn_enter_established_state()` (`proto/bgp/bgp.c:1334-1335`) checks `(rem->add_path & BGP_ADD_PATH_RX)` and `(rem->add_path & BGP_ADD_PATH_TX)`, any invalid value with bit 0 or bit 1 set silently enables ADD-PATH TX/RX on the session despite BIRD logging that it ignored the capability, desynchronizing 4-byte Path ID NLRI framing.

## Reproduction

### 1. Deterministic DetSim Reproduction
```bash
./repro_detsim.sh
```
Observed output:
```text
b1: Got ADD-PATH capability with unknown value 255, ignoring
[check_bird] VIOLATION P3 (invalid_addpath_cap_applied) node=0 conn=1 af_idx=0 remote_caps.add_path=255 (must be <= 3 per RFC 7911)
User check failed at sys_state 2e5fbf4978c963ed!
Reach illegal state.
```

### 2. Standalone Vanilla BIRD 2.x Reproduction (Unmodified `CZ-NIC/bird` `master` `7372d1f27`)
```bash
./repro_vanilla.sh /path/to/vanilla/bird /path/to/vanilla/birdcl
```
Observed output:
```text
2026-12-30 18:55:58.587 <WARN> b1: Got ADD-PATH capability with unknown value 255, ignoring
2026-12-30 18:55:58.587 <TRACE> b1: BGP session established
  BGP state:          Established
```

## Minimal Fix
Track validation failure (e.g. `int invalid = 0;`) or `goto skip_addpath;` so the second `for` loop is skipped whenever any entry has `!val || val > BGP_ADD_PATH_FULL`.
