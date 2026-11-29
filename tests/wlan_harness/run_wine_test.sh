#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
WINE_ROOT="${WINE_ROOT:-$HOME/Library/Application Support/BambuScan/BuildCache/Wine/Wine Stable.app/Contents/Resources/wine}"

WINE_USER_DIR="$(mktemp -d /tmp/bs_wine_XXXXXX)"
OVERLAY_DIR="$WINE_USER_DIR/runtime"
trap 'rm -rf "$WINE_USER_DIR"' EXIT
export WINEPREFIX="${WINEPREFIX:-$WINE_USER_DIR/prefix}"

# Prepare a lightweight APFS/symlink Wine runtime overlay so our custom builtin
# wlanapi.dll + wlanapi.so take precedence at dll_paths[0] without modifying Wine Stable.app.
python3 - "$WINE_ROOT" "$OVERLAY_DIR" "$REPO_ROOT/wine-dlls/wlanapi/build" <<'PY'
import os, pathlib, shutil, subprocess, sys

wroot = pathlib.Path(sys.argv[1])
ov = pathlib.Path(sys.argv[2])
wbuild = pathlib.Path(sys.argv[3])

def clone_or_copy(src: pathlib.Path, dst: pathlib.Path):
    if dst.is_symlink():
        dst.unlink()
    if dst.exists():
        return
    # Use macOS APFS copyfile clone (-c) when available so @loader_path stays in overlay with 0 extra disk usage.
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True)
    if res.returncode != 0:
        shutil.copy2(src, dst)

(ov / "bin").mkdir(parents=True, exist_ok=True)
(ov / "lib" / "wine" / "x86_64-windows").mkdir(parents=True, exist_ok=True)
(ov / "lib" / "wine" / "x86_64-unix").mkdir(parents=True, exist_ok=True)

for rel in ["share", "lib/wine/i386-windows"]:
    dst = ov / rel
    if not dst.exists() and not dst.is_symlink():
        dst.symlink_to(wroot / rel)

for item in (wroot / "lib").iterdir():
    if item.name == "wine":
        continue
    dst = ov / "lib" / item.name
    if not dst.exists() and not dst.is_symlink():
        dst.symlink_to(item)

# Mirror bin/* (copy binaries, preserve relative symlinks such as wineboot -> wine)
for item in (wroot / "bin").iterdir():
    dst = ov / "bin" / item.name
    if item.is_symlink():
        if not dst.exists() and not dst.is_symlink():
            dst.symlink_to(os.readlink(item))
    else:
        clone_or_copy(item, dst)

# Copy/clone x86_64-unix/* so @loader_path/ntdll.so resolves inside OVERLAY_DIR (single ntdll.so instance!)
for item in (wroot / "lib" / "wine" / "x86_64-unix").iterdir():
    if item.name == "wlanapi.so":
        continue
    clone_or_copy(item, ov / "lib" / "wine" / "x86_64-unix" / item.name)

# Symlink x86_64-windows/*.dll except wlanapi.dll
for item in (wroot / "lib" / "wine" / "x86_64-windows").iterdir():
    if item.name == "wlanapi.dll":
        continue
    dst = ov / "lib" / "wine" / "x86_64-windows" / item.name
    if not dst.exists() and not dst.is_symlink():
        dst.symlink_to(item)

# Install latest built wlanapi.dll and wlanapi.so
for sub, fname in [("x86_64-windows", "wlanapi.dll"), ("x86_64-unix", "wlanapi.so")]:
    dst = ov / "lib" / "wine" / sub / fname
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    shutil.copy2(wbuild / sub / fname, dst)
PY

WINE_BIN="$OVERLAY_DIR/bin/wine"
WINE_SERVER="$OVERLAY_DIR/bin/wineserver"

export WINESERVER="$WINE_SERVER"
# mscoree/mshtml off: a fresh prefix otherwise blocks on a hidden Mono/Gecko install prompt.
export WINEDLLOVERRIDES="wlanapi=b;mscoree,mshtml=;winemenubuilder.exe=d"
export BAMBUSCAN_ENGINE_SOCK="$WINE_USER_DIR/wlan.sock"
export BAMBUSCAN_WLAN_SOCK="$BAMBUSCAN_ENGINE_SOCK"
export WINEDEBUG="${WINEDEBUG:--all,warn+heap}"  # warn+heap: disables LFH + tail-checks, so HeapValidate catches overflows

rm -f "$BAMBUSCAN_ENGINE_SOCK"
DAEMON_LOG="$WINE_USER_DIR/daemon.log"

"$SCRIPT_DIR/build/wlan_daemon" --socket "$BAMBUSCAN_ENGINE_SOCK" </dev/null >"$DAEMON_LOG" 2>&1 &
DPID=$!

cleanup() {
    kill -TERM "$DPID" 2>/dev/null || true
    wait "$DPID" 2>/dev/null || true
    rm -rf "$WINE_USER_DIR"
}
trap cleanup EXIT

for _ in $(seq 1 25); do
    if [ -S "$BAMBUSCAN_ENGINE_SOCK" ]; then
        break
    fi
    sleep 0.2
done

if [ ! -S "$BAMBUSCAN_ENGINE_SOCK" ]; then
    echo "wlan_daemon failed to start:"
    cat "$DAEMON_LOG"
    exit 1
fi

rc=0
"$WINE_BIN" "$SCRIPT_DIR/build/wlan_test.exe" || rc=$?
"$WINE_SERVER" -w || true
exit $rc
