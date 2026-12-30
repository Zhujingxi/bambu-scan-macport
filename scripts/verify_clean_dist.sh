#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APP_DIR="$ROOT/dist/Bambu Scan (macport).app"
DMG_PATH="$ROOT/dist/BambuScan-0.1.2-arm64.dmg"
REPO_ONLY=0
ALLOW_PARTIAL="${ALLOW_PARTIAL:-0}"

if [[ "${1:-}" == "--repo-only" ]]; then
  REPO_ONLY=1
fi

fail() {
  echo "AUDIT FAIL: $*" >&2
  exit 1
}

echo "==> [1/3] Auditing git repository tracked & pending files"
TRACKED_FILES="$(git -C "$ROOT" ls-files)"
STATUS_FILES="$(git -C "$ROOT" status --porcelain | cut -c4- | sed 's/^"//;s/"$//')"

check_git_paths() {
  local label="$1"
  local list="$2"
  while IFS= read -r path; do
    [[ -z "$path" ]] && continue
    case "$path" in
      crates/ptx2msl/tests/fixtures/*.ptx)
        continue
        ;;
      *.exe|*.msi|*.dll|*.so|*.dylib|*.model|*.fatbin|*.cubin|*.ptx|*.bspreset|*.qm|*.dmg|*.app|*.app/*|ExtractedApp/*|ExtractedPTX/*|WinePrefix/*|Bambu_Scan_*|*/gs_emul.c)
        fail "$label contains prohibited binary/proprietary file: $path"
        ;;
    esac
  done <<< "$list"
}

check_git_paths "git ls-files" "$TRACKED_FILES"
check_git_paths "git status" "$STATUS_FILES"
echo "    OK: git tree contains zero proprietary or distribution binaries"

if [[ "$REPO_ONLY" == "1" ]]; then
  echo "AUDIT PASSED (--repo-only)"
  exit 0
fi

audit_app_bundle() {
  local bundle="$1"
  local label="$2"
  echo " -> Auditing $label ($bundle)"

  [[ -d "$bundle/Contents/MacOS" ]] || fail "$label missing Contents/MacOS"
  [[ -f "$bundle/Contents/Info.plist" ]] || fail "$label missing Contents/Info.plist"
  cmp -s "$ROOT/packaging/S1_HELPER_NOTICE.txt" "$bundle/Contents/Resources/S1_HELPER_NOTICE.txt" ||
    fail "$label has a missing or incorrect S1 helper license notice"
  local wine_dir="$bundle/Contents/Resources/wine"
  local legacy_mesa="$wine_dir/mesa-zink"
  [[ ! -e "$legacy_mesa" && ! -L "$legacy_mesa" ]] || fail "$label contains the legacy Mesa shader replacements"
  if [[ -d "$wine_dir" || "$ALLOW_PARTIAL" != "1" ]]; then
    (
      cd "$wine_dir/mesa" &&
        shasum -a 256 -c --status <<'CHECKSUMS'
82899c9768c70fa060be588eb1fa831abbb83c6bed4071a4c7df86abb89bb12a  opengl32.dll
ee6a83b17f59075a0d35cc782c522131d7c536b21d58070bd8faa5ae5689735b  libgallium_wgl.dll
CHECKSUMS
    ) || fail "$label is missing the stock Mesa 26.3.1 OpenGL DLLs or their checksums differ"
    # GPU OpenGL built by wine-dlls/mesa-kk from pinned Mesa: zink DLLs plus the x86_64 KosmicKrisp Vulkan driver
    local kk="$wine_dir/mesa-kk"
    for f in opengl32.dll libgallium_wgl.dll MESA_NOTICE.txt vulkan/libMoltenVK.dylib vulkan/libvulkan_kosmickrisp.dylib; do
      [[ -f "$kk/$f" ]] || fail "$label missing mesa-kk/$f"
    done
    for f in "$kk"/vulkan/*.dylib; do
      [[ "$(file -b "$f")" == *x86_64* ]] || fail "$label ${f#$bundle/} is not x86_64 (Wine runs under Rosetta)"
    done
  fi
  plutil -lint "$bundle/Contents/Info.plist" >/dev/null || fail "$label Info.plist failed plutil -lint"

  local launcher="$bundle/Contents/MacOS/BambuScanLauncher"
  [[ -x "$launcher" ]] || fail "$label missing BambuScanLauncher"
  local launcher_arch
  launcher_arch="$(file -b "$launcher")"
  [[ "$launcher_arch" == *"arm64"* ]] || fail "$label BambuScanLauncher is not arm64: $launcher_arch"

  if [[ -f "$bundle/Contents/MacOS/bambuscan-engine" ]]; then
    local engine_arch
    engine_arch="$(file -b "$bundle/Contents/MacOS/bambuscan-engine")"
    [[ "$engine_arch" == *"arm64"* ]] || fail "$label bambuscan-engine is not arm64: $engine_arch"
  elif [[ "$ALLOW_PARTIAL" != "1" ]]; then
    fail "$label missing Contents/MacOS/bambuscan-engine"
  fi

  codesign --verify --strict --verbose=2 "$bundle" || fail "$label codesign verification failed"

  # Ensure ZERO proprietary Bambu Scan assets or vendor binaries exist inside bundle
  while IFS= read -r -d '' f; do
    local rel="${f#$bundle/}"
    local base
    base="$(basename "$f")"
    case "$base" in
      Bambu_Scan_*.exe|"Bambu Scan.exe"|"Bambu Scan Launcher.exe"|"Bambu Scan Preheat.exe"|crashpad_handler.exe|DeepFusion.dll|Superdog.dll|SceneRenderer.dll|Meas.dll|Mesh.dll|MeshDiscret.dll|recon_forte.dll|core_grail.dll|stitch_glide.dll|Qt6*.dll|opencv_*.dll|pcl_*.dll|mkl_*.dll|TK*.dll|OpenCL.dll|nvinfer_plugin*.dll|nvonnxparser*.dll|cudnn*.dll|cublas*.dll|BambuScanConfig.db|BambuScanSmartConfig.db|*.model|*.ptx|*.fatbin|*.cubin|*.bspreset|*.qm)
        fail "$label contains prohibited proprietary file: $rel"
        ;;
    esac

    # Outside Contents/Resources/wine/, reject ANY .exe/.dll
    if [[ "$rel" != Contents/Resources/wine/* ]]; then
      case "$base" in
        *.exe|*.dll)
          fail "$label contains unexpected Windows binary outside Wine runtime: $rel"
          ;;
      esac
    else
      # Even inside Wine runtime, reject oversized (>2 MiB) cudart/nvinfer vendor redistributables
      case "$base" in
        cudart64_*.dll|nvinfer_*.dll)
          local sz
          sz="$(stat -f%z "$f")"
          if (( sz > 2097152 )); then
            fail "$label contains oversized vendor CUDA/TensorRT DLL ($sz bytes): $rel"
          fi
          ;;
      esac
    fi
  done < <(find "$bundle" -type f -print0)

  echo "    OK: $label passed clean-bundle, arm64 arch, and codesign checks"
}

echo "==> [2/3] Auditing dist/Bambu Scan (macport).app"
if [[ -d "$APP_DIR" ]]; then
  audit_app_bundle "$APP_DIR" "dist/Bambu Scan (macport).app"
else
  fail "dist/Bambu Scan (macport).app not found (run scripts/build_dmg.sh first)"
fi

echo "==> [3/3] Auditing mounted DMG ($DMG_PATH)"
[[ -f "$DMG_PATH" ]] || fail "DMG not found at $DMG_PATH"

MNT_DIR="$(mktemp -d /private/tmp/bambuscan-dmg-audit.XXXXXX)"
cleanup() {
  if mount | grep -q "on $MNT_DIR "; then
    hdiutil detach "$MNT_DIR" -quiet || hdiutil detach "$MNT_DIR" -force -quiet || true
  fi
  rmdir "$MNT_DIR" 2>/dev/null || true
}
trap cleanup EXIT

hdiutil attach "$DMG_PATH" -nobrowse -readonly -mountpoint "$MNT_DIR" -quiet
[[ -d "$MNT_DIR/Bambu Scan (macport).app" ]] || fail "Mounted DMG missing Bambu Scan (macport).app"
[[ -L "$MNT_DIR/Applications" ]] || fail "Mounted DMG missing /Applications symlink"
audit_app_bundle "$MNT_DIR/Bambu Scan (macport).app" "mounted DMG Bambu Scan (macport).app"

echo "AUDIT PASSED: checked repository paths, app bundle, and disk image."
