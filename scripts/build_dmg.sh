#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="0.1.0"
APP_NAME="Bambu Scan.app"
DIST_DIR="$ROOT/dist"
BUILD_DIR="$ROOT/build"
APP_DIR="$DIST_DIR/$APP_NAME"
DMG_PATH="$DIST_DIR/BambuScan-${VERSION}-arm64.dmg"
DMG_STAGE="$BUILD_DIR/dmg-staging"
SIGN_IDENTITY="${CODESIGN_IDENTITY:--}"
ALLOW_PARTIAL="${ALLOW_PARTIAL:-0}"

WINE_SRC_DEFAULT="$HOME/Library/Application Support/BambuScan/BuildCache/Wine/Wine Stable.app/Contents/Resources/wine"
WINE_SRC="${BAMBUSCAN_WINE_SRC:-$WINE_SRC_DEFAULT}"
if [[ ! -d "$WINE_SRC" && -d "/Applications/Wine Stable.app/Contents/Resources/wine" ]]; then
  WINE_SRC="/Applications/Wine Stable.app/Contents/Resources/wine"
fi

echo "==> Ensuring fresh build artifacts"
ALLOW_PARTIAL="$ALLOW_PARTIAL" "$ROOT/scripts/build_all.sh"

echo "==> Assembling $APP_DIR"
rm -rf "$APP_DIR" "$DMG_STAGE"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources" "$DMG_STAGE"

cp -f "$ROOT/packaging/Info.plist" "$APP_DIR/Contents/Info.plist"
cp -f "$BUILD_DIR/AppIcon.icns" "$APP_DIR/Contents/Resources/AppIcon.icns"
cp -f "$BUILD_DIR/bin/BambuScanLauncher" "$APP_DIR/Contents/MacOS/BambuScanLauncher"
chmod 755 "$APP_DIR/Contents/MacOS/BambuScanLauncher"

if [[ -x "$BUILD_DIR/bin/bambuscan-engine" ]]; then
  cp -f "$BUILD_DIR/bin/bambuscan-engine" "$APP_DIR/Contents/MacOS/bambuscan-engine"
  chmod 755 "$APP_DIR/Contents/MacOS/bambuscan-engine"
elif [[ "$ALLOW_PARTIAL" != "1" ]]; then
  echo "ERROR: Missing $BUILD_DIR/bin/bambuscan-engine" >&2
  exit 1
fi

if [[ -x "$BUILD_DIR/bin/bambuscan-ptx-compile" ]]; then
  cp -f "$BUILD_DIR/bin/bambuscan-ptx-compile" "$APP_DIR/Contents/MacOS/bambuscan-ptx-compile"
  chmod 755 "$APP_DIR/Contents/MacOS/bambuscan-ptx-compile"
fi

if [[ -d "$WINE_SRC" ]]; then
  echo "==> Bundling and trimming Wine runtime from $WINE_SRC"
  WINE_DEST="$APP_DIR/Contents/Resources/wine"
  ditto "$WINE_SRC" "$WINE_DEST"

  # Trim Wine Gecko & Mono installers (~300 MB bloat not needed by Bambu Scan)
  rm -rf "$WINE_DEST/share/wine/gecko" "$WINE_DEST/share/wine/mono"

  # Inject built PE64 DLLs and Unix .so libraries
  mkdir -p "$WINE_DEST/lib/wine/x86_64-windows" "$WINE_DEST/lib/wine/x86_64-unix"
  # wine-dlls/setupapi is a forwarding proxy: keep Wine's original under the name it forwards to
  python3 "$ROOT/wine-dlls/setupapi/rename_original.py" "$WINE_SRC/lib/wine/x86_64-windows/setupapi.dll" "$WINE_DEST/lib/wine/x86_64-windows/setupapw.dll"
  for dll in "$BUILD_DIR/wine-plugins/x86_64-windows/"*.dll "$BUILD_DIR/wine-plugins/x86_64-windows/"*.sys; do
    if [[ -f "$dll" ]]; then
      cp -f "$dll" "$WINE_DEST/lib/wine/x86_64-windows/"
    fi
  done
  for so in "$BUILD_DIR/wine-plugins/x86_64-unix/"*.so; do
    if [[ -f "$so" ]]; then
      cp -f "$so" "$WINE_DEST/lib/wine/x86_64-unix/"
    fi
  done

  # OpenGL 4.6: macOS OpenGL stops at 4.1 but SceneRenderer's shaders need GLSL 440-460, so ship
  # Mesa's llvmpipe opengl32 (MIT). The launcher copies it next to Bambu Scan.exe (opengl32=n,b).
  MESA_VER="26.3.1"
  MESA_SHA256="c7d8c39f43a248a06debb5523d39facb58d0e029e0334ed49bfd23273e4809cf"
  MESA_7Z="$BUILD_DIR/cache/mesa3d-$MESA_VER-release-mingw.7z"
  if [[ ! -f "$MESA_7Z" ]]; then
    echo "==> Downloading Mesa $MESA_VER (mesa-dist-win)"
    mkdir -p "$BUILD_DIR/cache"
    curl -fL --retry 3 -o "$MESA_7Z.part" \
      "https://github.com/pal1000/mesa-dist-win/releases/download/$MESA_VER/mesa3d-$MESA_VER-release-mingw.7z"
    mv "$MESA_7Z.part" "$MESA_7Z"
  fi
  if ! echo "$MESA_SHA256  $MESA_7Z" | shasum -a 256 -c - >/dev/null; then
    rm -f "$MESA_7Z"
    echo "ERROR: Mesa archive SHA-256 mismatch (deleted; rerun to re-download)" >&2
    exit 1
  fi
  mkdir -p "$WINE_DEST/mesa"
  bsdtar -xf "$MESA_7Z" -C "$WINE_DEST/mesa" --strip-components 1 x64/opengl32.dll x64/libgallium_wgl.dll
  cp -f "$ROOT/packaging/MESA_NOTICE.txt" "$WINE_DEST/mesa/"
  # GPU OpenGL (zink on MoltenVK), built from source by wine-dlls/mesa-zink; the launcher prefers it
  # and falls back to the llvmpipe copy above with BAMBUSCAN_GL=llvmpipe
  ZINK_OUT="$ROOT/wine-dlls/mesa-zink/build/mesa"
  if [[ -f "$ZINK_OUT/libgallium_wgl.dll" ]]; then
    mkdir -p "$WINE_DEST/mesa-zink"
    cp -f "$ZINK_OUT/opengl32.dll" "$ZINK_OUT/libgallium_wgl.dll" "$ROOT/packaging/MESA_NOTICE.txt" "$WINE_DEST/mesa-zink/"
  else
    echo "WARN: $ZINK_OUT missing (make -C wine-dlls/mesa-zink); bundling CPU-only OpenGL"
  fi

  echo "==> Signing Mach-O Wine binaries and Unixlibs"
  while IFS= read -r -d '' bin; do
    kind="$(file -b "$bin")"
    if [[ "$kind" == *"Mach-O"* ]]; then
      if [[ "$kind" == *"executable"* ]]; then
        codesign --force --sign "$SIGN_IDENTITY" --options runtime --entitlements "$ROOT/packaging/Wine.entitlements" "$bin"
      else
        codesign --force --sign "$SIGN_IDENTITY" --options runtime "$bin"
      fi
    fi
  done < <(find "$WINE_DEST" -type f \( -perm -111 -o -name "*.dylib" -o -name "*.so" \) -print0)
elif [[ "$ALLOW_PARTIAL" != "1" ]]; then
  echo "ERROR: Wine runtime not found at $WINE_SRC" >&2
  exit 1
else
  echo "WARN: Skipping Wine runtime bundling because $WINE_SRC is missing (ALLOW_PARTIAL=1)"
fi

echo "==> Signing native arm64 executables and outer .app bundle"
if [[ -f "$APP_DIR/Contents/MacOS/bambuscan-ptx-compile" ]]; then
  codesign --force --sign "$SIGN_IDENTITY" --identifier io.github.bambus1.macport.ptx-compile --options runtime --entitlements "$ROOT/packaging/BambuScan.entitlements" "$APP_DIR/Contents/MacOS/bambuscan-ptx-compile"
fi
if [[ -f "$APP_DIR/Contents/MacOS/bambuscan-engine" ]]; then
  codesign --force --sign "$SIGN_IDENTITY" --identifier io.github.bambus1.macport.engine --options runtime --entitlements "$ROOT/packaging/BambuScan.entitlements" "$APP_DIR/Contents/MacOS/bambuscan-engine"
fi
codesign --force --sign "$SIGN_IDENTITY" --options runtime --entitlements "$ROOT/packaging/BambuScan.entitlements" "$APP_DIR/Contents/MacOS/BambuScanLauncher"
codesign --force --sign "$SIGN_IDENTITY" --options runtime --entitlements "$ROOT/packaging/BambuScan.entitlements" "$APP_DIR"

codesign --verify --strict --verbose=2 "$APP_DIR"

echo "==> Creating compressed DMG ($DMG_PATH)"
ditto "$APP_DIR" "$DMG_STAGE/$APP_NAME"
ln -s /Applications "$DMG_STAGE/Applications"
rm -f "$DMG_PATH"
hdiutil create \
  -volname "Bambu Scan $VERSION" \
  -srcfolder "$DMG_STAGE" \
  -ov \
  -format UDZO \
  -imagekey zlib-level=9 \
  "$DMG_PATH"

rm -rf "$DMG_STAGE"

echo "==> DMG ready: $DMG_PATH"
shasum -a 256 "$DMG_PATH"
