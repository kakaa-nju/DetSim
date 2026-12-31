#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
make -C "$DETSIM_ROOT" -j"$(nproc)" NP=2 release >/dev/null
cd "$SCRIPT_DIR"
DETSIM_SNAPSHOT_BACKEND=pages timeout 15 bash -c 'python3 -c "
cmds = [\"sw 0\"] + [\"si\"]*260 + [\"sw 1\"] + [\"si\"]*40
for _ in range(5):
    cmds += [\"sw 0\"] + [\"si\"]*40 + [\"sw 1\"] + [\"si\"]*40
cmds.append(\"q\")
print(\"\\n\".join(cmds))
" | ../../../../tracer -n -c ./bug01.json' 2>&1 | grep -E "VIOLATION|User check failed|Reach illegal state|Disabled after Cease|Administrative shutdown|BGP session established"
