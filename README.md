# Bambu Scan for macOS (unofficial)

Run Bambu Lab's Windows-only **Bambu Scan** 3D scanner software on Apple Silicon Macs. The app bundles Wine, a Metal 3 CUDA engine and a Wi-Fi bridge, so Bambu Scan runs natively on Apple Silicon without an NVIDIA GPU.

> [!WARNING]
> **This is an unofficial community project. It is not affiliated with, endorsed by or supported by Bambu Lab.**
> Don't report problems with this port to Bambu Lab support. Open an [issue here](https://github.com/Zhujingxi/bambu-scan-macport/issues) instead.

This repository contains **no Bambu Lab software**. You download the official Windows installer yourself and the app imports it on first launch.

## What works

Tested with Bambu Scan `01.00.00.50` on Apple Silicon (macOS 14+).

| Feature | Status |
| --- | --- |
| App UI and 3D viewport (OpenGL 4.6 via Mesa) | ✅ |
| CUDA compute on Metal 3 (fusion, meshing, calibration) | ✅ |
| Texture restoration and super-resolution on Metal | ✅ |
| Connecting over the scanner's Wi-Fi hotspot | ✅ |
| Saving and exporting projects | ✅ |
| Direct USB 3.0 connection | ❌ not supported (use Wi-Fi) |
| Intel Macs | ❌ not supported |

## Requirements

- Apple Silicon Mac (`arm64`) with macOS 14.0 (Sonoma) or later
- **Rosetta 2** (the setup window can install it for you)
- **Location Services** and **Local Network** access for Wi-Fi
- About 4 GB of free disk space

## Install

1. Download `BambuScan-0.1.0-arm64.dmg` from the [latest release](https://github.com/Zhujingxi/bambu-scan-macport/releases/latest), open it and drag **Bambu Scan.app** into `/Applications`.
2. Because the app is not notarized, clear the quarantine flag once:
   ```bash
   xattr -dr com.apple.quarantine "/Applications/Bambu Scan.app"
   ```
3. Open **Bambu Scan**. On first launch, the setup wizard lets you download `Bambu_Scan_01.00.00.50_public_win64.exe` from Bambu Lab or pick a local copy (a file in `~/Downloads` is detected automatically).
4. Allow **Location** and **Local Network** access when macOS asks, then connect to the scanner over Wi-Fi.

Exports saved to `D:\` appear in `~/Library/Application Support/BambuScan/SharedExports/`, and projects in `E:\` are stored in `~/Library/Application Support/BambuScan/UserFiles/Documents/`.

## Usage

Normally you just open **Bambu Scan** from `/Applications`. The menu bar icon opens the exports folder, logs folder, shader cache reset, and app data reset.

### Check that everything works

```bash
"/Applications/Bambu Scan.app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

### Import an installer from the command line

```bash
"/Applications/Bambu Scan.app/Contents/MacOS/BambuScanLauncher" \
  --import-installer ~/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe
```

### Reset and import again

Deletes `~/Library/Application Support/BambuScan/` (back up `SharedExports/` first) so the setup wizard runs again on next launch:

```bash
"/Applications/Bambu Scan.app/Contents/MacOS/BambuScanLauncher" --reset-app-data
```

### Uninstall

Back up `~/Library/Application Support/BambuScan/SharedExports/`, then remove the app and its data:

```bash
"/Applications/Bambu Scan.app/Contents/MacOS/BambuScanLauncher" --reset-app-data
rm -rf "/Applications/Bambu Scan.app" ~/Library/Caches/io.github.bambus1.macport
```

## Common problems

Run `--headless-smoke` first. Logs are in `~/Library/Application Support/BambuScan/Logs/`.

| Problem | Fix |
| --- | --- |
| macOS says **Bambu Scan** is damaged or can't be opened | Run `xattr -dr com.apple.quarantine "/Applications/Bambu Scan.app"`. |
| Rosetta 2 is missing | Click **Install Rosetta 2...** in the setup window, or run `softwareupdate --install-rosetta --agree-to-license`. |
| First launch takes a few minutes | CUDA kernels are compiled to Metal once and cached. Later launches start in under a second. |
| Wi-Fi scan shows no networks or blank SSIDs | Enable **Location Services** for **Bambu Scan** in **System Settings → Privacy & Security → Location Services**. |
| Internet drops while connected to the scanner | Expected: Wi-Fi is joined to the scanner's hotspot. Use wired Ethernet if you need both. |
| Shader errors after a macOS update | Click **Clear Metal Shader Cache** in the menu bar and relaunch. |

## Build from source

You need an Apple Silicon Mac (macOS 14+) with Xcode Command Line Tools, [Rust](https://rustup.rs/), `mingw-w64` (`brew install mingw-w64`), `python3`, and Wine Stable at `/Applications/Wine Stable.app` (or set `BAMBUSCAN_WINE_SRC`). The GPU OpenGL build ([`wine-dlls/mesa-zink`](wine-dlls/mesa-zink/Makefile)) also needs [`uv`](https://docs.astral.sh/uv/) and `bison` 3 (`brew install bison`).

```bash
# Build all components and package dist/BambuScan-0.1.0-arm64.dmg
./scripts/build_dmg.sh

# Audit that no proprietary files are included
./scripts/verify_clean_dist.sh

# Run compiler tests and headless smoke check
cargo test
"./dist/Bambu Scan.app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

## What this repo does

Bambu Scan doesn't work on macOS under plain Wine. This repo fixes each problem:

| Problem under Wine on macOS | What this repo does | Code |
| --- | --- | --- |
| Setting up Wine, Rosetta 2 and the app by hand | First-run wizard imports the official installer into an isolated Wine prefix | [`macos-app/`](macos-app/) |
| No NVIDIA GPU or CUDA 12 on Apple Silicon | Translates CUDA PTX kernels to Metal 3 (`ptx2msl`) and bridges `cudart64_12.dll` to a native arm64 Metal engine | [`crates/ptx2msl/`](crates/ptx2msl/), [`native/metal-runtime/`](native/metal-runtime/), [`wine-dlls/cudart64_12/`](wine-dlls/cudart64_12/) |
| Texture restoration and super-resolution require TensorRT | Native Metal/MPS replacement behind `rc_super_resolution.dll` and a `nvinfer_10.dll` stub | [`native/sr-runtime/`](native/sr-runtime/), [`wine-dlls/rc_super_resolution/`](wine-dlls/rc_super_resolution/), [`wine-dlls/nvinfer_10/`](wine-dlls/nvinfer_10/) |
| macOS OpenGL stops at 4.1, but the 3D viewport needs 4.6 | Bundles Mesa built from source with zink (GL on MoltenVK, so it renders on the GPU), MoltenVK workarounds enabled for Windows builds and geometry shaders emulated with tessellation (Metal has none); Mesa `llvmpipe` stays as the CPU fallback (`BAMBUSCAN_GL=llvmpipe`) | [`wine-dlls/mesa-zink`](wine-dlls/mesa-zink/Makefile), [`scripts/build_dmg.sh`](scripts/build_dmg.sh), [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt) |
| The app can't control Wi-Fi to join the scanner's hotspot | Replacement `wlanapi.dll` bridged to macOS CoreWLAN | [`wine-dlls/wlanapi/`](wine-dlls/wlanapi/), [`native/wlan-runtime/`](native/wlan-runtime/) |
| VRAM check fails on Unified Memory | Replacement `gpu_info.dll` reporting Unified Memory capacity | [`wine-dlls/gpu_info/`](wine-dlls/gpu_info/) |
| Missing C11 threading symbols under Wine | Minimal `vcruntime140_threads.dll` backed by Win32 primitives | [`wine-dlls/vcruntime140_threads/`](wine-dlls/vcruntime140_threads/) |

Technical audits and benchmarks are in [`docs/`](docs/).

## License

Bambu Scan is proprietary software owned by Bambu Lab and is not included here. Bundled third-party components (Wine, Mesa / LLVM — see [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt)) keep their own licenses.
