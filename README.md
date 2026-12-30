# Bambu Scan (macport)

Run Bambu Lab's Windows **Bambu Scan** 3D scanner software on Apple Silicon Macs. The wrapper uses Wine to run the user-installed Windows app and bridges CUDA compute, USB, and Wi-Fi to macOS.

> [!WARNING]
> **This is an unofficial community project. It is not affiliated with, endorsed by or supported by Bambu Lab.**
> Don't report problems with this port to Bambu Lab support. Open an [issue here](https://github.com/Zhujingxi/bambu-scan-macport/issues) instead.

The wrapper's source and distribution contain the macOS launcher and compatibility code. On first launch, download the official Windows installer from Bambu Lab and select it in the setup window. The wrapper imports it into your local Wine prefix under `~/Library/Application Support/BambuScan/`.

## What works

Tested with Bambu Scan `01.00.00.50` on Apple Silicon running macOS 26.6.2.

Also tested with Bambu Scan `01.00.00.50` on macOS 27.0.1 (Apple M5 Pro, 64 GB): line scanning at 60 fps over Wi-Fi. The first launch with an empty cache took about 9 minutes for shader prewarm; later launches took under a minute thanks to the Metal cache.

| Feature | Status |
| --- | --- |
| App UI and 3D viewport (OpenGL 4.6 via Mesa zink on the GPU on macOS 26+, llvmpipe on the CPU before that) | ✅ |
| CUDA compute on Metal 3 (live scan and marker preview, fusion, meshing, calibration) | ✅ |
| Texture restoration and super-resolution on Metal | ✅ |
| Direct USB 3.0/3.1 connection (Bambu Lab S1 `39ED:0004`, SuperSpeed 5 Gb/s) | ✅ |
| Connecting over the scanner's Wi-Fi hotspot | ✅ |
| Account sign-in (`bambu-scan://` OAuth callback) | ✅ |
| Saving, exporting projects, and **Export to Bambu Studio** | ✅ |
| Intel Macs | ❌ not supported |

## Requirements

- Apple Silicon Mac (`arm64`). Prebuilt release packages target **macOS 26.0** in their native helpers (`bambuscan-engine` and `bambuscan-ptx-compile`); compatibility with macOS 14 and 15 is unverified.
- **Rosetta 2** (the setup window can install it for you)
- **Location Services** and **Local Network** access for Wi-Fi scanning
- **At least 8 GB of free disk space** (for the app, Windows installer, Wine prefix, shader cache, and build outputs if building from source), plus space for scan projects. In testing, build outputs, the installed app, Windows installer, fresh Wine prefix, and shader cache totaled **6.3 GB**, excluding build prerequisites.

## Install

1. Download the arm64 `.dmg` from [GitHub Releases](https://github.com/Zhujingxi/bambu-scan-macport/releases), or [build the disk image from source](#build-from-source). Open the disk image and drag **Bambu Scan (macport).app** into `/Applications`.
2. Because the app is not notarized, clear the quarantine flag once:
   ```bash
   xattr -dr com.apple.quarantine "/Applications/Bambu Scan (macport).app"
   ```
3. Open **Bambu Scan (macport)**. Use the setup wizard's link to download the official Windows installer (tested with `Bambu_Scan_01.00.00.50_public_win64.exe`) in your browser, then click **Choose Local Installer (.exe)...** to import it. The setup picker skips SHA-256 pinning so newer Windows releases can also be imported directly. If you already have the installer on disk, you can also [import it from the command line](#import-an-installer-from-the-command-line).
4. Wait for initial CUDA shader precompilation. With an empty cache, the first launch takes several minutes (about **6 minutes** on an Apple M5 Max, including just over **5 minutes** for 46 shader modules); `~/Library/Application Support/BambuScan/Logs/prewarm.log` can go several minutes between updates. Later launches reuse the cache.
5. Allow **Location** and **Local Network** access when macOS asks (for Wi-Fi), then connect to the scanner over USB or Wi-Fi.

Exports saved to `D:\` appear in `~/Library/Application Support/BambuScan/SharedExports/`. Files explicitly saved to `E:\` appear in `~/Library/Application Support/BambuScan/UserFiles/Documents/`. To find projects created from **My project**, also check `~/Library/Application Support/BambuScan/WinePrefix/drive_c/users/<username>/Documents/BambuScan/Projects/`. Each project has a `project.bspr` and companion scan data. Back up its entire directory.

**Export to Bambu Studio** opens the exported OBJ files in the installed macOS Bambu Studio. Restart Bambu Scan after installing Studio so the launcher can detect it.

### Open project files

Wine only sees `C:`, `D:` (the `SharedExports` folder, also reachable via **Open Shared Exports Folder** in the menu bar), `E:` and an empty `Z:`. To open a project (`.bsprz`) or other file, copy it into `SharedExports` and pick it from `D:\`.

Optionally, expose one more folder as a drive letter, for example `H:`. This shares only that folder, survives restarts (the launcher only manages `c`, `d`, `e` and `z`), and makes Finder drag and drop from that folder work:

```bash
ln -s ~/Downloads "$HOME/Library/Application Support/BambuScan/WinePrefix/dosdevices/h:"
```

Undo it with `rm "$HOME/Library/Application Support/BambuScan/WinePrefix/dosdevices/h:"`. Never link your whole home folder: the Wine prefix is isolated on purpose, and Windows software would get access to all of your files.

## Usage

Normally you just open **Bambu Scan (macport)** from `/Applications`. Once `Bambu Scan.exe` launches, the wrapper runs as a menu bar accessory so there is no duplicate Dock icon. The menu bar icon opens the exports folder, logs folder, Wi-Fi Location status, shader cache reset, and app data reset.

### Check a connection or review a scan

Open **Scanner Diagnostics…** from the menu bar and click **Refresh** after reconnecting or pausing a scan. It reads USB link speed from macOS and checks the current Wine session for the S1 handshake and Wi-Fi discovery errors. It leaves the USB interface available to Bambu Scan.

**Export Scan CSV…** saves one row per second of the latest blue laser scan. The report shows reconstruction input frames, marker coverage and failure messages. A value of `-1` means tracking evidence is unavailable. An infrared scan shows the latest successful match index separately, starting at zero. If the laser report is historical, its CSV covers that older scan.

### Back up and restore a project

1. Pause scanning, save the project and wait for saving to finish. Choose **Back Up Project…** and select the folder containing `project.bspr` and `project.json`. Allow space for the whole folder plus 5 GB. Unfinished projects may fail to reopen.
2. Backups live under `~/Library/Application Support/S1ScanBackups/` and survive **Reset / Remove App Data**. Each backup gets its own timestamped directory.
3. Choose **Restore Project Copy…** and select the project folder inside a backup. In Bambu Scan, use **File → Open Project** to open the new `D:\S1-Work-<UUID>\project.bspr`. Each restore creates a separate working copy in SharedExports, which reset removes.

### Check that everything works

```bash
"/Applications/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

### Import an installer from the command line

Verifies the tested `01.00.00.50` SHA-256 by default (add `--no-verify` to import a different version):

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
| Menu bar shows **Preparing CUDA shaders…** | The wrapper precompiles shaders in parallel (bounded by available memory) before opening the scan UI. An empty cache can take several minutes to build. Later launches reuse cached `.msl` source, `.ptxmeta-v1` metadata, and Metal `.binarchive` files. Follow `Logs/prewarm.log` for progress. |
| Scanner is not detected over USB | Only one process can claim the S1 USB device at a time: quit other USB tools first, then check with `tests/usb_harness` (see [docs/HARDWARE_TEST_CHECKLIST.md](docs/HARDWARE_TEST_CHECKLIST.md)). |
| Wi-Fi scan shows no networks or blank SSIDs, or the scanner hotspot is not joined automatically | Allow **Location Services** for **Bambu Scan (macport)**. macOS asks on first launch; if you declined, or the permission was reset (ad-hoc-signed updates get a new code signature, so macOS may ask again after an update), click **Wi-Fi Location: Grant Access...** in the launcher menu (it opens System Settings), or enable it in **System Settings → Privacy & Security → Location Services**, then relaunch. |
| Internet drops while connected to the scanner | Expected: Wi-Fi is joined to the scanner's hotspot. Use wired Ethernet if you need both. |
| Wi-Fi connection drops every few minutes for about 25-35 s (**Device offline**, then reconnect) | Set **AirDrop** to **No One** and turn off **Handoff** (System Settings → General). AWDL/Continuity channel switching stalls the scanner link. In one test, this took 3 drops in 19 minutes down to 0. |
| Scanner hotspot is not found automatically | Allow **Location Services** (see above) and **Local Network** for **Bambu Scan (macport)**. Without Location access, CoreWLAN returns no SSIDs. |
| Scanner won't connect after it was restarted | A stale session can block the connection. Power the scanner off and on again. |
| Scrolling or zooming in the viewport jumps wildly with a smooth-scroll tool (for example Mos) | These tools send oversized wheel deltas to Wine. Disable smooth scrolling for **Bambu Scan (macport)** in the tool's per-app exceptions. |
| Shader errors after a macOS update | Click **Clear Metal Shader Cache** in the menu bar and relaunch. |
| The scanner needs a restart to reconnect after closing Bambu Scan | Close the Bambu Scan window or choose **Quit** in the launcher's menu bar menu so the scanner can log out. Quitting from Wine's Dock icon or app menu can interrupt logout. If Bambu Scan stays open after 10 seconds, the launcher cancels the quit request. Finish any save dialog and try again. |
| 3D view draws wrongly or crashes on the GPU | Start with CPU rendering: `open --env BAMBUSCAN_GL=llvmpipe "/Applications/Bambu Scan (macport).app"`. |
| UI looks blurry on a non-Retina monitor | Bambu Scan picks Retina rendering (`RetinaMode`, `LogPixels`) from the scale of the main display (the one with the menu bar) at startup; older builds always rendered at twice the resolution and scaled down. If detection picks the wrong mode, force it: `open --env BAMBUSCAN_RETINA=off "/Applications/Bambu Scan (macport).app"` (`on` forces Retina, `auto` is the default). GUI apps do not inherit shell variables, so use `open --env`. Detection runs only at startup: restart the app after you change the main display. |

## Build from source

A full DMG build requires an Apple Silicon Mac with Xcode Command Line Tools and a **macOS 26 or newer SDK** for the Metal 4 APIs used by [`wine-dlls/mesa-kk`](wine-dlls/mesa-kk/Makefile). The build includes KosmicKrisp even if you plan to use the Mesa `llvmpipe` CPU fallback at runtime. You also need [Rust](https://rustup.rs/), `mingw-w64` (`brew install mingw-w64`), `python3`, and Wine Stable at `/Applications/Wine Stable.app`. To use Wine from another location, set `BAMBUSCAN_WINE_SRC` to the Wine runtime directory. The GPU OpenGL build also needs [`uv`](https://docs.astral.sh/uv/), `bison` 3, and Mesa's build-time dependencies (`brew install bison llvm spirv-llvm-translator libclc spirv-tools pkgconf`).

Check your active SDK with `xcrun --sdk macosx --show-sdk-version`. A clean build using the standalone Command Line Tools with SDK `26.4.1` passed the DMG audit and headless smoke test. For that DMG, `vtool -show-build` reported a minimum of macOS `14.0` for `BambuScanLauncher` and `26.0` for `bambuscan-engine` and `bambuscan-ptx-compile`.

```bash
# Build all components and package dist/BambuScan-0.1.2-arm64.dmg
# (runs scripts/build_all.sh internally)
./scripts/build_dmg.sh

# Check the source paths, app bundle, and disk image before distribution
./scripts/verify_clean_dist.sh

# Run compiler tests, headless smoke check, and launcher regression tests
cargo test
"./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --headless-smoke
python3 tests/launcher_test.py "./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher"
```

The DMG audit (`verify_clean_dist.sh`), `--headless-smoke`, launcher regression suite (`tests/launcher_test.py`), and USB probe have been verified on an Apple M5 Max running macOS 26.6.2 with Wine 11.0. Pushing a Git tag builds, audits, and publishes the arm64 `.dmg` to GitHub Releases via [`.github/workflows/build-installer.yml`](.github/workflows/build-installer.yml).

### Scanner tests and profiling

Run the offline bridge tests on a Mac with Rosetta. Copy timings use synthetic buffers and simulated synchronization. The [scanner test workflow](.github/workflows/scanner-tests.yml) also builds the launcher and runs the Swift tests.

```bash
tests/cudart_offline/run.sh --timing
tests/cudart_copy/run.sh --sanitize
tests/cudart_copy/run.sh --bench
python3 -B -m unittest discover -s tests/scan_profile
```

To create an HTML timeline from existing laser logs, run `python3 -B tools/scan_profile/live_profile.py --recent`. For bridge timings, quit Bambu Scan and build a separate developer app in `dist/profile/` with the prerequisites above.

```bash
BAMBUSCAN_PROFILE=1 ./scripts/build_dmg.sh
python3 -B tools/scan_profile/live_profile.py --start
```

Scan manually, pause for a preview, then quit the app to finish the report. Keep the terminal open throughout. The profiler writes numeric traces, reports, CSV files and timelines under `build/scan_profile/`. Each process can write up to 128 MiB of trace data. Timing instrumentation adds overhead.

## What this repo does

Bambu Scan doesn't work on macOS under plain Wine. This repo fixes each problem:

| Problem under Wine on macOS | What this repo does | Code |
| --- | --- | --- |
| Setting up Wine, Rosetta 2, OAuth login, and Studio handoff by hand | First-run wizard imports the official installer into an isolated Wine prefix, runs as an `LSUIElement` menu bar accessory to avoid a duplicate Dock icon, forwards `bambu-scan://` OAuth callbacks, and hands off **Export to Bambu Studio** to native macOS Bambu Studio (with a fresh macOS `TMPDIR`) | [`macos-app/`](macos-app/), [`packaging/bambu-scan-open-studio`](packaging/bambu-scan-open-studio) |
| No NVIDIA GPU or CUDA 12 on Apple Silicon | Translates CUDA PTX kernels to Metal 3 (`ptx2msl`, with on-disk translation cache plus serialized 64-bit/vector volatile and CAS atomics), precompiles modules in parallel bounded by memory, and bridges `cudart64_12.dll` (including syncing dirty mapped CUDA–OpenGL textures on CUDA sync points for live laser/marker preview) to a native arm64 Metal engine | [`crates/ptx2msl/`](crates/ptx2msl/), [`native/metal-runtime/`](native/metal-runtime/), [`native/engine/`](native/engine/), [`wine-dlls/cudart64_12/`](wine-dlls/cudart64_12/) |
| Texture restoration and super-resolution require TensorRT | Native Metal/MPS replacement behind `rc_super_resolution.dll` and a `nvinfer_10.dll` stub | [`native/sr-runtime/`](native/sr-runtime/), [`wine-dlls/rc_super_resolution/`](wine-dlls/rc_super_resolution/), [`wine-dlls/nvinfer_10/`](wine-dlls/nvinfer_10/) |
| macOS OpenGL stops at 4.1, but the 3D viewport needs 4.6 | On macOS 26+, bundles Mesa zink (GL on Vulkan) and Mesa's KosmicKrisp Vulkan driver (Vulkan on Metal 4, with geometry shaders) from a pinned Mesa commit with three patches (`kk-residency.patch` for >32 GL windows, `shaderimage-unsized.patch` for unsized FBO compute image textures used by the live scanner preview, and `win32-swapchain-extent.patch` to clamp Win32 swapchains to at least 1×1); selected via a `libMoltenVK.dylib` shim with `mesa_glthread=false` to avoid wineserver stalls on per-point `glGet*` calls. Stock Mesa llvmpipe stays as the CPU fallback on older macOS and with `BAMBUSCAN_GL=llvmpipe` | [`wine-dlls/mesa-kk/`](wine-dlls/mesa-kk/Makefile), [`scripts/build_dmg.sh`](scripts/build_dmg.sh), [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt) |
| Wired USB 3.0/3.1 scanner access fails under Wine on macOS | IOKit-backed `wineusb.sys`/`wineusb.so` bus driver exposing Bambu Lab S1 (`39ED:0004` and `807C:706D`), `winusb.dll` WinUSB API implementation, and `setupapi.dll` forwarding proxy (`setupapw.dll`) adding `SPDRP_ENUMERATOR_NAME` and `CM_Get_Parent` for libusb | [`wine-dlls/wineusb/`](wine-dlls/wineusb/), [`wine-dlls/winusb/`](wine-dlls/winusb/), [`wine-dlls/setupapi/`](wine-dlls/setupapi/) |
| The app can't control Wi-Fi to join the scanner's hotspot | Replacement `wlanapi.dll` bridged to macOS CoreWLAN (hosted in-process inside the launcher so Location Services TCC applies to the app bundle) | [`wine-dlls/wlanapi/`](wine-dlls/wlanapi/), [`native/wlan-runtime/`](native/wlan-runtime/) |
| GPU driver and VRAM checks fail on Apple Silicon Unified Memory | Replacement `gpu_info.dll` reporting Unified Memory capacity, `nvml.dll` stub reporting driver 572.60 / CUDA 12.8 and host memory, and `WINE_D3D_CONFIG=VideoMemorySize` derived from Metal's working set size | [`wine-dlls/gpu_info/`](wine-dlls/gpu_info/), [`wine-dlls/nvml/`](wine-dlls/nvml/), [`macos-app/WineManager.swift`](macos-app/WineManager.swift) |
| OpenMP meshing crashes, missing 64-bit dynamic loops, and Rosetta CPU oversubscription | Forwarding `vcomp140.dll` proxy to Wine's `vcomp.dll` that strips MSVC's `0x20` chunked flag, implements `_vcomp_for_dynamic_init_i8`/`_next_i8`, and serializes nested OpenMP regions (`omp_set_nested`) | [`wine-dlls/vcomp140/`](wine-dlls/vcomp140/) |
| Superdog soft-license activation fails under Wine 11 | Forwarding `advapi32.dll` proxy (`advapi3w.dll`) normalizing `RRF_RT_REG_SZ \| RRF_RT_REG_EXPAND_SZ` without `RRF_NOEXPAND` in `RegGetValueA/W` to match Windows 8.1+ behavior | [`wine-dlls/advapi32/`](wine-dlls/advapi32/) |
| Missing C11 threading symbols under Wine | Minimal `vcruntime140_threads.dll` backed by Win32 primitives | [`wine-dlls/vcruntime140_threads/`](wine-dlls/vcruntime140_threads/) |

The packaged Wine runtime applies [`tools/fix_wine_directory_sharing.py`](tools/fix_wine_directory_sharing.py) to `kernelbase.dll` to fix an issue that could leave an imported `.bssub` subproject empty. If you encountered this with an earlier build, reopen your original `.bssub` in the updated build and check the point or triangle count. Custom Wine builds can check directory rename support with [`tests/gui_harness/dirrename.c`](tests/gui_harness/dirrename.c).

[`tools/fix_wine_diskspace_file_path.py`](tools/fix_wine_diskspace_file_path.py) additionally patches `open_device_root` in `kernelbase.dll` so `GetDiskFreeSpaceExW` works on a file path. The MSVC `std::filesystem::space` otherwise falls back to a `\\?\GLOBALROOT\Device\HarddiskVolumeN\` path that Wine cannot resolve ([WineHQ bug 60620](https://bugs.winehq.org/show_bug.cgi?id=60620)), which broke the free disk space check. Because `GetDriveTypeW`, `GetDiskFreeSpaceW` and `GetDiskSpaceInformationW` share that code path, they now also accept file paths, as on Windows. This is harmless: they only read volume information, and directory and drive-root paths behave as before. Custom Wine builds can check this with [`tests/gui_harness/diskspace.c`](tests/gui_harness/diskspace.c).

See the [offline functional test results](docs/OFFLINE_TEST_RESULTS.md) and the [hardware test checklist](docs/HARDWARE_TEST_CHECKLIST.md).

## License

Thanks to **TommyZihao and contributors** for [Bambu-Scan-for-Mac v1.2.0](https://github.com/TommyZihao/Bambu-Scan-for-Mac/tree/8a5bafe54e9989118a20f16d1613ff49a65a178f). This port adapts their scanner diagnostics, scan quality reports, project backup and recovery, profiler, narrow-row copy optimization and offline tests. The app includes their [MIT license and copyright notice](packaging/S1_HELPER_NOTICE.txt).

This wrapper's own code is under the [MIT License](LICENSE). It contains no Bambu Lab code or assets: the Windows app, its DLLs, and models are imported from the user's own copy of the official installer and stay under Bambu Lab's terms. "Bambu Lab" and "Bambu Scan" are trademarks of their owner and are used here only to name the software this wrapper runs.

Bundled third-party components keep their own licenses: Wine (LGPL-2.1, see [`packaging/WINE_NOTICE.txt`](packaging/WINE_NOTICE.txt)) and Mesa with LLVM (see [`packaging/MESA_NOTICE.txt`](packaging/MESA_NOTICE.txt)).
