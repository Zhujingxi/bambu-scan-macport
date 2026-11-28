#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SOCK="/tmp/bambuscan_test_$$.sock"
ENGINE="$ROOT/build/metal-runtime/bambuscan-engine-metal"
WINE_BIN="${WINE_BIN:-$HOME/Library/Application Support/BambuScan/BuildCache/Wine/Wine Stable.app/Contents/Resources/wine/bin/wine}"

"$ENGINE" --socket "$SOCK" &
ENG_PID=$!
cleanup() {
    kill "$ENG_PID" 2>/dev/null || true
    wait "$ENG_PID" 2>/dev/null || true
    rm -f "$SOCK"
}
trap cleanup EXIT

for _ in $(seq 1 50); do
    [ -S "$SOCK" ] && break
    sleep 0.05
done

export BAMBUSCAN_ENGINE_SOCK="$SOCK"
export MVK_CONFIG_LOG_LEVEL="${MVK_CONFIG_LOG_LEVEL:-0}"
export WINEPATH="Z:$(printf '%s' "$ROOT/build/wine-dlls/x86_64-windows" | tr '/' '\\')"
export WINEDLLPATH="$ROOT/build/wine-dlls"
export WINEDLLOVERRIDES="cudart64_12=b"
export WINEDEBUG="${WINEDEBUG:--all}"

"$WINE_BIN" "$ROOT/build/tests/cudart_test.exe" | tr -d '\r'
