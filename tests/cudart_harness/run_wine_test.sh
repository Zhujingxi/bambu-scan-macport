#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SOCK="/tmp/bambuscan_test_$$.sock"
ENGINE="$ROOT/build/metal-runtime/bambuscan-engine-metal"
if [ -z "${WINE_BIN:-}" ]; then
    if [ -x "$ROOT/dist/Bambu Scan (macport).app/Contents/Resources/wine/bin/wine" ]; then
        WINE_BIN="$ROOT/dist/Bambu Scan (macport).app/Contents/Resources/wine/bin/wine"
    else
        WINE_BIN="$HOME/Library/Application Support/BambuScan/BuildCache/Wine/Wine Stable.app/Contents/Resources/wine/bin/wine"
    fi
fi
WINESERVER_BIN="$(dirname "$WINE_BIN")/wineserver"

TMP_WINE_DIR="/tmp/bs_cudart_wine_$$"
mkdir -p "$TMP_WINE_DIR"
export WINEPREFIX="$TMP_WINE_DIR/prefix"

"$ENGINE" --socket "$SOCK" &
ENG_PID=$!
cleanup() {
    if [ -x "$WINESERVER_BIN" ]; then
        WINEDEBUG=-all "$WINESERVER_BIN" -k 2>/dev/null || true
    fi
    kill "$ENG_PID" 2>/dev/null || true
    wait "$ENG_PID" 2>/dev/null || true
    rm -f "$SOCK"
    rm -rf "$TMP_WINE_DIR"
}
trap cleanup EXIT

for _ in $(seq 1 50); do
    [ -S "$SOCK" ] && break
    sleep 0.05
done

export BAMBUSCAN_ENGINE_SOCK="$SOCK"
export MVK_CONFIG_LOG_LEVEL="${MVK_CONFIG_LOG_LEVEL:-0}"
export WINEPATH="Z:$(printf '%s' "$ROOT/build/wine-plugins/x86_64-windows" | tr '/' '\\')"
export WINEDLLPATH="$ROOT/build/wine-plugins"
export WINEDLLOVERRIDES="winemenubuilder.exe=d;mscoree=d;mshtml=d;cudart64_12=b;gpu_info=b"
export WINEDEBUG="${WINEDEBUG:--all}"

if [[ "${1:-}" == "--precompiled" ]]; then
    export BAMBUSCAN_REQUIRE_PRECOMPILED=1
    mkdir -p "$TMP_WINE_DIR/ptx/harness"
    "$WINE_BIN" "$ROOT/build/tests/cudart_test.exe" --dump-ptx | tr -d '\r' > "$TMP_WINE_DIR/ptx/harness/test.ptx"
    cp "$TMP_WINE_DIR/ptx/harness/test.ptx" "$TMP_WINE_DIR/ptx/harness/duplicate.ptx"
    "$ROOT/build/metal-runtime/bambuscan-ptx-compile" \
        --ptx-dir "$TMP_WINE_DIR/ptx" --engine-socket "$SOCK"
fi

"$WINE_BIN" "$ROOT/build/tests/cudart_test.exe" "$@" | tr -d '\r'
