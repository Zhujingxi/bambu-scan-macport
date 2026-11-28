#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob

export PATH="/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$ROOT/build"
BIN_DIR="$BUILD_DIR/bin"
WINE_PLUGINS_DIR="$BUILD_DIR/wine-plugins"
ALLOW_PARTIAL="${ALLOW_PARTIAL:-0}"

mkdir -p "$BIN_DIR" "$WINE_PLUGINS_DIR/x86_64-windows" "$WINE_PLUGINS_DIR/x86_64-unix"

echo "==> [1/5] Generating AppIcon.icns from assets/icon.svg"
swift "$ROOT/packaging/generate_icon.swift" "$ROOT/assets/icon.svg" "$BUILD_DIR/AppIcon.icns"

echo "==> [2/5] Building Rust ptx2msl crate"
if [[ -f "$ROOT/Cargo.toml" ]]; then
  if command -v cargo >/dev/null 2>&1; then
    cargo build --release --manifest-path "$ROOT/Cargo.toml"
  else
    echo "ERROR: cargo not found on PATH" >&2
    exit 1
  fi
else
  echo "SKIP: No Cargo.toml found"
fi

echo "==> [3/5] Building native arm64 engine & runtimes"
build_native_dir() {
  local dir="$1"
  if [[ -f "$dir/Makefile" ]]; then
    echo " -> make -C $dir"
    make -C "$dir"
  fi
}

if [[ -d "$ROOT/native" ]]; then
  for sub in "$ROOT/native"/*; do
    [[ -d "$sub" ]] || continue
    [[ "$(basename "$sub")" == "engine" ]] && continue
    build_native_dir "$sub"
  done
  if [[ -d "$ROOT/native/engine" ]]; then
    build_native_dir "$ROOT/native/engine"
  fi
fi
if [[ -d "$ROOT/engine" ]]; then
  build_native_dir "$ROOT/engine"
fi

# Collect built native binaries if present
for candidate in \
  "$ROOT/native/engine/bambuscan-engine" \
  "$ROOT/native/metal-engine/bambuscan-engine" \
  "$ROOT/engine/bambuscan-engine" \
  "$ROOT/target/release/bambuscan-engine" \
  "$ROOT/build/bambuscan-engine"
do
  if [[ -x "$candidate" ]]; then
    cp -f "$candidate" "$BIN_DIR/bambuscan-engine"
    break
  fi
done

for candidate in \
  "$ROOT/build/metal-runtime/bambuscan-ptx-compile" \
  "$ROOT/native/metal-runtime/bambuscan-ptx-compile" \
  "$ROOT/native/engine/bambuscan-ptx-compile" \
  "$ROOT/native/ptx-compile/bambuscan-ptx-compile" \
  "$ROOT/engine/bambuscan-ptx-compile" \
  "$ROOT/target/release/bambuscan-ptx-compile" \
  "$ROOT/build/bambuscan-ptx-compile"
do
  if [[ -x "$candidate" ]]; then
    cp -f "$candidate" "$BIN_DIR/bambuscan-ptx-compile"
    break
  fi
done

if [[ ! -x "$BIN_DIR/bambuscan-engine" ]]; then
  if [[ "$ALLOW_PARTIAL" == "1" ]]; then
    echo "WARN: bambuscan-engine binary not built yet (ALLOW_PARTIAL=1)"
  else
    echo "ERROR: bambuscan-engine binary not produced. Expected native engine target." >&2
    exit 1
  fi
fi

echo "==> [4/5] Building native arm64 macos-app (BambuScanLauncher)"
swiftc -O \
  -target arm64-apple-macosx14.0 \
  -lz \
  -framework AppKit \
  -framework UniformTypeIdentifiers \
  -framework Metal \
  -framework CryptoKit \
  -framework CoreLocation \
  -framework CoreWLAN \
  -Xlinker -ObjC \
  -o "$BIN_DIR/BambuScanLauncher" \
  "$ROOT/macos-app/"*.swift \
  "$ROOT/native/wlan-runtime/libbs_wlan.a"
file "$BIN_DIR/BambuScanLauncher"

echo "==> [5/5] Building Wine PE64 .dlls and Unix .so modules"
if [[ -d "$ROOT/wine-dlls" ]]; then
  # Put bundled Wine bin on PATH if present so winegcc/winebuild are discovered
  WINE_CACHE_BIN="$HOME/Library/Application Support/BambuScan/BuildCache/Wine/Wine Stable.app/Contents/Resources/wine/bin"
  if [[ -d "$WINE_CACHE_BIN" ]]; then
    export PATH="$WINE_CACHE_BIN:$PATH"
  fi

  for sub in "$ROOT/wine-dlls"/*; do
    [[ -d "$sub" && -f "$sub/Makefile" ]] || continue
    echo " -> make -C $sub"
    if ! make -C "$sub"; then
      if [[ "$ALLOW_PARTIAL" == "1" ]]; then
        echo "WARN: make -C $sub failed (ALLOW_PARTIAL=1)"
      else
        exit 1
      fi
    fi
    for dll in \
      "$sub"/*.dll \
      "$sub"/build/*.dll \
      "$sub"/build/x86_64-windows/*.dll \
      "$sub"/build/x86_64-windows/*.sys
    do
      if [[ -f "$dll" ]]; then
        cp -f "$dll" "$WINE_PLUGINS_DIR/x86_64-windows/"
      fi
    done
    for so in \
      "$sub"/*.so \
      "$sub"/build/*.so \
      "$sub"/build/x86_64-unix/*.so
    do
      if [[ -f "$so" ]]; then
        cp -f "$so" "$WINE_PLUGINS_DIR/x86_64-unix/"
      fi
    done
  done
  for dll in "$BUILD_DIR/wine-dlls/x86_64-windows/"*.dll; do
    if [[ -f "$dll" ]]; then
      cp -f "$dll" "$WINE_PLUGINS_DIR/x86_64-windows/"
    fi
  done
  for so in "$BUILD_DIR/wine-dlls/x86_64-unix/"*.so; do
    if [[ -f "$so" ]]; then
      cp -f "$so" "$WINE_PLUGINS_DIR/x86_64-unix/"
    fi
  done
fi

echo "Build complete -> $BIN_DIR"
