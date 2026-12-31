#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DETSIM_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
make -C "$DETSIM_ROOT" -j"$(nproc)" NP=2 release >/dev/null
cd "$SCRIPT_DIR"
DETSIM_SNAPSHOT_BACKEND=pages timeout 20 bash -c 'python3 -c "
cmds = [\"sw 0\"] + [\"si\"]*260
for _ in range(3):
    cmds += [\"sw 1\"] + [\"si\"]*30 + [\"sw 0\"] + [\"si\"]*50
cmds += [\"sw 1\", \"si timeout\"] + [\"si\"]*30
cmds += [\"sw 0\"] + [\"si\"]*60
for _ in range(2):
    cmds += [\"sw 0\", \"si timeout\"] + [\"si\"]*40
cmds += [\"sw 1\", \"si timeout\"] + [\"si\"]*40
for _ in range(3):
    cmds += [\"sw 0\"] + [\"si\"]*50 + [\"sw 1\"] + [\"si\"]*30
cmds += [\"sw 1\", \"si timeout\"] + [\"si\"]*30
cmds += [\"sw 0\"] + [\"si\"]*60
cmds += [\"sw 0\", \"si timeout\"] + [\"si\"]*40
cmds += [\"sw 1\", \"si timeout\"] + [\"si\"]*40
for _ in range(4):
    cmds += [\"sw 0\"] + [\"si\"]*50 + [\"sw 1\"] + [\"si\"]*30
cmds.append(\"q\")
print(\"\\n\".join(cmds))
" | ../../../../tracer -n -c ./bug04.json' 2>&1 | grep -E "VIOLATION|User check failed|Reach illegal state|BGP session established|graceful restart|Long-lived|State changed to stop|BGP session closed"
