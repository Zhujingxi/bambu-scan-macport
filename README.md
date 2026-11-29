# Bambu Scan (macport)

Run Bambu Lab's Windows **Bambu Scan** 3D scanner software on Apple Silicon Macs. The wrapper uses Wine to run the user-installed Windows app and bridges CUDA compute and Wi-Fi to macOS.

> [!WARNING]
> **This is an unofficial community project. It is not affiliated with, endorsed by or supported by Bambu Lab.**
> Don't report problems with this port to Bambu Lab support. Open an [issue here](https://github.com/Zhujingxi/bambu-scan-macport/issues) instead.

The wrapper's source and distribution contain the macOS launcher and compatibility code. On first launch, supply the official Windows installer or download it from Bambu Lab. The wrapper imports it into your local Wine prefix under `~/Library/Application Support/BambuScan/`.

## What works

Tested with Bambu Scan `01.00.00.50` on Apple Silicon (macOS 14+).

| Feature | Status |
| --- | --- |
| App UI and 3D viewport (OpenGL 4.6 via Mesa zink on the GPU on macOS 26+, llvmpipe on the CPU before that) | ✅ |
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

1. [Build the disk image](#build-from-source), open `dist/BambuScan-0.1.0-arm64.dmg`, and drag **Bambu Scan (macport).app** into `/Applications`.
2. Because the app is not notarized, clear the quarantine flag once:
   ```bash
   xattr -dr com.apple.quarantine "/Applications/Bambu Scan (macport).app"
   ```
3. Open **Bambu Scan**. On first launch, the setup wizard lets you download `Bambu_Scan_01.00.00.50_public_win64.exe` from Bambu Lab or pick a local copy (a file in `~/Downloads` is detected automatically).
4. Allow **Location** and **Local Network** access when macOS asks, then connect to the scanner over Wi-Fi.

Exports saved to `D:\` appear in `~/Library/Application Support/BambuScan/SharedExports/`. Files explicitly saved to `E:\` appear in `~/Library/Application Support/BambuScan/UserFiles/Documents/`. To find projects created from **My project**, also check `~/Library/Application Support/BambuScan/WinePrefix/drive_c/users/<username>/Documents/BambuScan/Projects/`. Each project has a `project.bspr` and companion scan data. Back up its entire directory.

**Export to Bambu Studio** opens the exported OBJ files in the installed macOS Bambu Studio. Restart Bambu Scan after installing Studio so the launcher can detect it.

## Usage

Normally you just open **Bambu Scan** from `/Applications`. The menu bar icon opens the exports folder, logs folder, shader cache reset, and app data reset.

### Check that everything works

```bash
"/Applications/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

### Import an installer from the command line

```bash
"/Applications/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" \
  --import-installer ~/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe
```

### Reset and import again

Deletes `~/Library/Application Support/BambuScan/` so the setup wizard runs again on next launch. Back up your project directories and exports first.

```bash
"/Applications/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --reset-app-data
```

### Uninstall

Back up your project directories and exports, then remove the app and its data.

```bash
"/Applications/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --reset-app-data
rm -rf "/Applications/Bambu Scan (macport).app" ~/Library/Caches/io.github.bambus1.macport
```

## Common problems

Run `--headless-smoke` first. Logs are in `~/Library/Application Support/BambuScan/Logs/`.

| Problem | Fix |
| --- | --- |
| macOS says **Bambu Scan** is damaged or can't be opened | Run `xattr -dr com.apple.quarantine "/Applications/Bambu Scan (macport).app"`. |
| Rosetta 2 is missing | Click **Install Rosetta 2...** in the setup window, or run `softwareupdate --install-rosetta --agree-to-license`. |
| Menu bar shows **Preparing CUDA shaders…** | The wrapper prepares shaders before opening the scan UI. An empty cache can take more than 10 minutes to build. Later launches reuse the translated shader source and Metal archives. Follow `Logs/prewarm.log` for progress. |
| Wi-Fi scan shows no networks or blank SSIDs | Enable **Location Services** for **Bambu Scan** in **System Settings → Privacy & Security → Location Services**. |
| Internet drops while connected to the scanner | Expected: Wi-Fi is joined to the scanner's hotspot. Use wired Ethernet if you need both. |
| Shader errors after a macOS update | Click **Clear Metal Shader Cache** in the menu bar and relaunch. |
| 3D view draws wrongly or crashes on the GPU | Start with CPU rendering: `open --env BAMBUSCAN_GL=llvmpipe "/Applications/Bambu Scan (macport).app"`. |

## Build from source

You need an Apple Silicon Mac (macOS 14+) with Xcode Command Line Tools, [Rust](https://rustup.rs/), `mingw-w64` (`brew install mingw-w64`), `python3`, and Wine Stable at `/Applications/Wine Stable.app` (or set `BAMBUSCAN_WINE_SRC` to the Wine runtime directory). The GPU OpenGL build ([`wine-dlls/mesa-kk`](wine-dlls/mesa-kk/Makefile)) also needs [`uv`](https://docs.astral.sh/uv/), `bison` 3 and, for Mesa's build-time compilers, `brew install bison llvm spirv-llvm-translator libclc spirv-tools pkgconf`.

```bash
# Build all components and package dist/BambuScan-0.1.0-arm64.dmg
./scripts/build_dmg.sh

# Check the source paths, app bundle, and disk image before distribution
./scripts/verify_clean_dist.sh

# Run compiler tests and headless smoke check
cargo test
"./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

## What this repo does

Bambu Scan doesn't work on macOS under plain Wine. This repo fixes each problem:

| Problem under Wine on macOS | What this repo does | Code |
| --- | --- | --- |
| Setting up Wine, Rosetta 2 and the app by hand | First-run wizard imports the official installer into an isolated Wine prefix | [`macos-app/`](macos-app/) |
| No NVIDIA GPU or CUDA 12 on Apple Silicon | Translates CUDA PTX kernels to Metal 3 (`ptx2msl`) and bridges `cudart64_12.dll` to a native arm64 Metal engine | [`crates/ptx2msl/`](crates/ptx2msl/), [`native/metal-runtime/`](native/metal-runtime/), [`wine-dlls/cudart64_12/`](wine-dlls/cudart64_12/) |
| Texture restoration and super-resolution require TensorRT | Native Metal/MPS replacement behind `rc_super_resolution.dll` and a `nvinfer_10.dll` stub | [`native/sr-runtime/`](native/sr-runtime/), [`wine-dlls/rc_super_resolution/`](wine-dlls/rc_super_resolution/), [`wine-dlls/nvinfer_10/`](wine-dlls/nvinfer_10/) |
| macOS OpenGL stops at 4.1, but the 3D viewport needs 4.6 | On macOS 26+, bundles Mesa zink (GL on Vulkan) and Mesa's KosmicKrisp Vulkan driver (Vulkan on Metal 4, with geometry shaders), both built from a pinned Mesa commit (plus a small generic KosmicKrisp fix for apps with more than 32 GL windows), so the viewport renders on the GPU; KosmicKrisp is selected for Wine at launch through a small `libMoltenVK.dylib` shim, leaving Wine's MoltenVK untouched. Stock Mesa llvmpipe stays as the CPU fallback on older macOS and with `BAMBUSCAN_GL=llvmpipe` | [`wine-dlls/mesa-kk`](wine-dlls/mesa-kk/Makefile), [`scripts/build_dmg.sh`](scripts/build_dmg.sh), [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt) |
| The app can't control Wi-Fi to join the scanner's hotspot | Replacement `wlanapi.dll` bridged to macOS CoreWLAN | [`wine-dlls/wlanapi/`](wine-dlls/wlanapi/), [`native/wlan-runtime/`](native/wlan-runtime/) |
| VRAM check fails on Unified Memory | Replacement `gpu_info.dll` reporting Unified Memory capacity | [`wine-dlls/gpu_info/`](wine-dlls/gpu_info/) |
| Missing C11 threading symbols under Wine | Minimal `vcruntime140_threads.dll` backed by Win32 primitives | [`wine-dlls/vcruntime140_threads/`](wine-dlls/vcruntime140_threads/) |

The packaged Wine runtime fixes an issue that could leave an imported `.bssub` subproject empty. If you encountered this with an earlier build, reopen your original `.bssub` in the updated build and check the point or triangle count. Custom Wine builds can check directory rename support with `tests/gui_harness/dirrename.c`.

See the [offline functional test results](docs/OFFLINE_TEST_RESULTS.md) and the [hardware test checklist](docs/HARDWARE_TEST_CHECKLIST.md).

## License

This wrapper's own code is under the [MIT License](LICENSE). It contains no Bambu Lab code or assets: the Windows app, its DLLs, models and icon are imported from the user's own copy of the official installer and stay under Bambu Lab's terms. "Bambu Lab" and "Bambu Scan" are trademarks of their owner and are used here only to name the software this wrapper runs.

Bundled third-party components keep their own licenses: Wine (LGPL-2.1, see [`packaging/WINE_NOTICE.txt`](packaging/WINE_NOTICE.txt)) and Mesa with LLVM (see [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt)).
