# Bambu Scan macOS Hardware Test & Pre-Flight Runbook

Practical pre-flight and hardware bring-up checklist for **Bambu Scan on Apple Silicon** (`io.github.bambus1.macport`).  
Reference hardware for this checklist is an **M4 Mac mini (`Mac16,10`)** with wired Ethernet (`en0`), Wi-Fi 6 (`en1`), a Metal 3 GPU, and Rosetta 2. See the [README requirements](../README.md#requirements) for macOS compatibility with the packaged app.

> **Scope & Isolation Guarantee**: All mutable runtime state, extracted Windows binaries, Wine prefix, WLAN profiles, logs, and Metal shader caches stay strictly inside `~/Library/Application Support/BambuScan/`. Wine `Z:\` points to an empty `RestrictedRoot/` directory rather than `/`.

---

## 1. Official Installer Acquisition & Import

- **Official Windows Installer**: `Bambu_Scan_01.00.00.50_public_win64.exe`
- **Expected SHA-256** (`NSISExtractor.expectedSHA256`):
  ```text
  fb4f9f0d15bfd5a819b118d2b567a25596da520d1fab309056dcfa9e2f7c0013
  ```

### Option A: GUI Setup Window (Recommended on First Run)

1. Launch `dist/Bambu Scan (macport).app` via Finder or `open "dist/Bambu Scan (macport).app"`.
2. In the **Bambu Scan Setup** window (`InstallerSetupWindowController`), confirm pre-flight checks:
   - **Architecture:** `arm64 (Apple Silicon)`
   - **Metal 3 GPU:** `Metal 3` supported
   - **Rosetta 2:** `Installed` (if missing, click **Install Rosetta 2...**, which invokes `/usr/sbin/softwareupdate --install-rosetta --agree-to-license`)
   - **Wi-Fi Location:** `Authorized` (click **Grant...** if prompted; see Section 3)
3. Acquire and import the installer:
   - Download `Bambu_Scan_01.00.00.50_public_win64.exe` from `https://bambulab.com/en/download/bambu-scan` (click **Open Bambu Lab Download Page...** to open it in your browser).
   - Click **Choose Local Installer (.exe)...** and select the downloaded `.exe` file to start extraction.

### Option B: CLI Import

Import directly from Terminal (no Windows drivers or VC++ installers are executed):

```bash
"./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" \
  --import-installer ~/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe
```

What `NSISExtractor` does:
- Verifies SHA-256 against `fb4f9f0d15bfd5a819b118d2b567a25596da520d1fab309056dcfa9e2f7c0013` (override only for testing via `--no-verify`).
- Extracts `$INSTDIR/Bambu Scan/` into `~/Library/Application Support/BambuScan/WinePrefix/drive_c/BambuScan/`.
- Extracts `$COMMONAPPDATA/BambuScan/` (offline OTA firmware archives) into `~/Library/Application Support/BambuScan/WinePrefix/drive_c/ProgramData/BambuScan/` (skip with `--skip-firmware`).
- Explicitly skips `$PLUGINSDIR`, `$INSTDIR/TempFile`, and `$INSTDIR/Drivers` (`NSISExtractor.skipPrefixes`).

---

## 2. M4 Metal Shader Cache Pre-Warm

`bambuscan-engine` and `bambuscan-ptx-compile` translate CUDA `sm_89` PTX fatbins into Metal Shading Language and cache translated `.msl` source, `.ptxmeta-v1` metadata (`crates/ptx2msl/src/translation_cache.rs`), and compiled `MTLBinaryArchive` (`.binarchive`) files under:

```text
~/Library/Application Support/BambuScan/Cache/Metal/
```

The runtime cache key hashes PTX bytes, the Metal GPU device name, and cache salt **`bs-ptx2msl-v8`** (`native/metal-runtime/bs_metal_runtime.mm`).

### Check Shader Preparation at GUI Startup

After importing the installer, launch the app and follow `Logs/prewarm.log`. `bambuscan-ptx-compile --app-dir ... --engine-socket ...` sends all CUDA modules to `bambuscan-engine` in parallel across worker threads bounded by system memory (up to 8 workers, 1 per 8 GiB RAM, with in-engine compile concurrency budgeted to `physicalMemory / 3`). The engine creates and retains all CUDA-to-Metal pipelines before the launcher starts Wine. Startup fails if a pipeline cannot be prepared. During the session, the engine rejects any CUDA module missing from preparation (`BAMBUSCAN_REQUIRE_PRECOMPILED=1`).

To benchmark compilation and populate the persistent Metal archive cache separately, run:

```bash
"./dist/Bambu Scan (macport).app/Contents/MacOS/bambuscan-ptx-compile" \
  --app-dir "$HOME/Library/Application Support/BambuScan/WinePrefix/drive_c/BambuScan" \
  --cache-dir "$HOME/Library/Application Support/BambuScan/Cache/Metal"
```

### Expected Compilation Scope & Timings

Measured sequentially on `Apple M5 Max` (GUI startup runs modules in parallel when memory allows):
- **Cold sequential compilation**: ~**7 minutes**, dominated by two large modules.
- **Warm reload in the same process**: **< 1 second** (`263.36 ms` total across all `MTLBinaryArchive` reloads). Later launches reuse cached `.msl` + `.ptxmeta-v1` translations and Metal archives, though a new engine process still loads and binds pipelines before opening the UI.

---

## 3. macOS Location Services Permission (CoreWLAN SSIDs)

macOS redacts Wi-Fi SSIDs and scan network names in CoreWLAN unless Location Services is authorized for the `.app` bundle.

### Launch Rules & IPC Architecture

- **Always launch via Finder or `open`:**
  ```bash
  open "dist/Bambu Scan (macport).app"
  ```
  Never expect Terminal-spawned child binaries to carry GUI TCC permissions—processes launched directly inside Terminal inherit Terminal's TCC context rather than `Bambu Scan (macport).app`'s bundle state.
- **In-process CoreWLAN IPC (`Run/wlan.sock`)**:
  - `BambuScanLauncher` hosts the CoreWLAN IPC server in-process at `~/Library/Application Support/BambuScan/Run/wlan.sock` and exports `BAMBUSCAN_WLAN_SOCK` to Wine (`wine-dlls/wlanapi/unixlib.c` prefers `BAMBUSCAN_WLAN_SOCK` and falls back to `BAMBUSCAN_ENGINE_SOCK` / `Run/engine.sock`).
  - Because `CWWiFiClient` executes inside `BambuScanLauncher` itself, macOS attributes all CoreWLAN queries directly to `Bambu Scan (macport).app` (`io.github.bambus1.macport`), which carries `NSLocationUsageDescription`, `NSLocationWhenInUseUsageDescription`, `NSLocationAlwaysAndWhenInUseUsageDescription`, and `NSLocalNetworkUsageDescription` in `packaging/Info.plist`.
  - Under Hardened Runtime the entitlement `com.apple.security.personal-information.location` (in `packaging/BambuScan.entitlements`) is also required; without it locationd shows no dialog ("doesn't have the entitlement, not sending #AuthPrompt").

### Granting & Resetting TCC State

1. On first launch, `AppDelegate` calls `LocationPermissionController.shared.requestIfNeeded()` — click **Allow** on the macOS Location Services prompt.
2. If you previously clicked Don't Allow or need to verify status:
   - Check **Wi-Fi Location: Authorized** vs. **Wi-Fi Location: Grant Access...** in the Bambu Scan menu bar or status bar icon (`cube.transparent`).
   - Clicking **Grant...** / **Open Settings...** / **Wi-Fi Location: Grant Access...** either triggers the prompt (if `.notDetermined`) or opens **System Settings → Privacy & Security → Location Services**.
3. **Ad-hoc Rebuild Caveat (`CODESIGN_IDENTITY="-"`)**:
   - `scripts/build_dmg.sh` defaults to ad-hoc signing (`CODESIGN_IDENTITY="-"`). Every rebuild changes the app's CDHash, which can invalidate macOS TCC Location trust across rebuilds.
   - After rebuilding `dist/Bambu Scan (macport).app` with ad-hoc signing, reset Location TCC for the bundle identifier and re-grant on next launch (or sign with a persistent certificate via `CODESIGN_IDENTITY="..." ./scripts/build_dmg.sh`):
     ```bash
     tccutil reset Location io.github.bambus1.macport
     open "dist/Bambu Scan (macport).app"
     ```

---

## 4. Scanner-Free Offline GUI & Compute Smoke Checks

Before attaching a physical Bambu Lab S1, verify the launcher, OpenGL renderer, MSVC OpenMP runtime, CUDA-to-Metal compute pipeline, and UI automation tools offline.

### 4.1 Headless Launcher Smoke Check

```bash
"./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --headless-smoke
```

Confirms `arm64`, Metal 3 device, Rosetta 2, filesystem hygiene (`Z:\` -> `RestrictedRoot/`, `D:\` -> `SharedExports/`, `E:\` -> `UserFiles/Documents/`), `bambuscan-engine` socket readiness (`Run/engine.sock`), `wineboot -u` Wine prefix setup, and `cmd /c echo WINE_SMOKE_OK`.

### 4.2 Offline Geometry Inputs (`D:\` = `SharedExports/`)

`tests/gui_harness/make_test_data.py` generates two scanner-free 3D test inputs in `~/Library/Application Support/BambuScan/SharedExports/` (mapped to `D:\` inside Wine):
- `D:\torus_noisy.obj` — noisy torus (`R=40 mm`, `r=15 mm`, 200×100 grid, **40,000 triangles**, mm units)
- `D:\sphere_cloud.asc` — oriented point cloud (`x y z nx ny nz`, radius 30 mm, **60,000 points**)

If `SharedExports/` is empty or reset, regenerate them with:

```bash
python3 tests/gui_harness/make_test_data.py \
  "$HOME/Library/Application Support/BambuScan/SharedExports"
```

Load `D:\torus_noisy.obj` and `D:\sphere_cloud.asc` inside Bambu Scan to validate file import, OpenGL 3D viewport rendering, mesh/point-cloud compute passes, and texture Super-Resolution (`BAMBUSCAN_SR_MODE=metal`).

### 4.3 Critical Wine DLL Overrides & GPU Trace Logging

`WineManager.buildWineEnvironment` sets:
```text
WINEDLLOVERRIDES="winemenubuilder.exe=d;mscoree=d;mshtml=d;cudart64_12=b;rc_super_resolution=b;wlanapi=b;nvinfer_10=b;nvml=b;gpu_info=b;vcruntime140_threads=b;vcomp140=n,b;opengl32=n,b"
```
- **`opengl32=n,b`**: On macOS 26+, the launcher copies GPU OpenGL from `Contents/Resources/wine/mesa-kk/` (Mesa zink on KosmicKrisp with `MESA_GL_VERSION_OVERRIDE=4.6`, `MESA_GLSL_VERSION_OVERRIDE=460`, `DYLD_LIBRARY_PATH=.../mesa-kk/vulkan`) beside `Bambu Scan.exe`. On macOS < 26 or when `BAMBUSCAN_GL=llvmpipe` is set, it falls back to stock Mesa `26.3.1` `llvmpipe` from `Contents/Resources/wine/mesa/` (`GALLIUM_DRIVER=llvmpipe`). Both modes set `mesa_glthread=false` to avoid wineserver round-trip stalls on per-point `glGet*` calls during Feature fitting. (`SceneRenderer` fails on macOS's OpenGL 4.1 ceiling.)
- **`vcomp140=n,b`**: Allows an optional native MSVC `vcomp140.dll` in `C:\BambuScan\` if supplied (`$INSTDIR/Bambu Scan/` itself does not ship `vcomp140.dll` because it lives inside the skipped `VC_redist.x64.exe` prerequisites). The bundled builtin `wine-dlls/vcomp140` proxies to Wine's `vcomp.dll` and adds three fixes: (1) strips MSVC's `0x20` (`FLAGS_CHUNKED`) bit and clamps `chunksize=0` to `1` in `_vcomp_for_dynamic_init` so `schedule(dynamic)` executes every iteration cleanly instead of crashing `Mesh.dll`, (2) implements the 64-bit dynamic loop pair `_vcomp_for_dynamic_init_i8`/`_next_i8` (needed by `core_grail.dll`/`post_vale.dll` when saving scans) on top of Wine's 32-bit scheduler, and (3) serializes nested OpenMP regions (`omp_set_nested` is a no-op) so texture mapping doesn't oversubscribe the CPU under Rosetta.
- **`nvml=b` & `WINE_D3D_CONFIG`**: `wine-dlls/nvml` reports NVIDIA driver `572.60` / CUDA `12.8` and host memory so startup graphics driver checks pass, while `WineManager` sets `WINE_D3D_CONFIG=VideoMemorySize=<MiB>` from Metal's `recommendedMaxWorkingSetSize` so DXGI doesn't report Wine's 1280 MiB fake card.
- **`advapi32.dll` (`advapi3w.dll`)**: Builtin forwarding proxy (`wine-dlls/advapi32`) that normalizes `RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ` without `RRF_NOEXPAND` in `RegGetValueA/W` to match Windows 8.1+ behavior so `Superdog.dll` local soft-license activation succeeds (required for outlier detection and meshing).
- **CUDA/Metal trace logging**: Set `BAMBUSCAN_CUDA_TRACE=1` (`wine-dlls/cudart64_12/cudart64_12_unix.c`) when launching to log kernel registration failures, launches, and batch errors to `Logs/wine.log` (and optionally `BAMBUSCAN_WINEDEBUG=...` to override the default `WINEDEBUG=-all`):
  ```bash
  BAMBUSCAN_CUDA_TRACE=1 open "dist/Bambu Scan (macport).app"
  ```

### 4.4 `tests/gui_harness` Helpers (`build/tests/`)

Build the Win64 diagnostic utilities into `build/tests/`:

```bash
make -C tests/gui_harness
```

This builds `glprobe.exe`, `vcomp_test.exe`, `wshot.exe`, `wuia.exe`, `threadtop.exe`, `glbench.exe`, `fboprobe.exe`, `vkfmtprobe.exe`, `dxgiprobe.exe`, `gstest.exe`, `dirrename.exe`, and `diskspace.exe`. Because the confined `WinePrefix` maps `Z:\` to empty `RestrictedRoot/`, copy helper `.exe`s inside `C:\` (for example `C:\BambuScan\` so `glprobe.exe` sits beside Mesa `opengl32.dll`/`libgallium_wgl.dll`, or `C:\windows\temp\`) and invoke them via Windows paths, then remove them and run `wineserver -k` afterward:

```bash
APP_BIN="./dist/Bambu Scan (macport).app/Contents/Resources/wine/bin"
C_APP="$HOME/Library/Application Support/BambuScan/WinePrefix/drive_c/BambuScan"
cp build/tests/{glprobe,vcomp_test}.exe "$C_APP/"

export WINEPREFIX="$HOME/Library/Application Support/BambuScan/WinePrefix"
export WINEDLLOVERRIDES="winemenubuilder.exe=d;mscoree=d;mshtml=d;vcomp140=n,b;opengl32=n,b"

# 1. Verify Mesa OpenGL 4.6 + GLSL 440/460 compilation
(cd "$C_APP" && "$APP_BIN/wine" 'C:\BambuScan\glprobe.exe')

# 2. Verify vcomp140 OpenMP dynamic-loop flags, 64-bit _i8 loops, and serialized nesting
(cd "$C_APP" && "$APP_BIN/wine" 'C:\BambuScan\vcomp_test.exe')

rm -f "$C_APP/glprobe.exe" "$C_APP/vcomp_test.exe"
"$APP_BIN/wineserver" -k
```

`diskspace.exe` checks `GetDiskFreeSpaceExW` on a file path, as the MSVC `std::filesystem::space` calls it; run it the same way from `C:\windows\temp\`. Expected output ends with `RESULT PASS (T1-T5)`. T6 is informational and is expected to print `FAIL` (Wine cannot resolve `\\?\GLOBALROOT` paths, WineHQ bug 60620); it does not affect the result.

For headless GUI inspection and driving Qt windows while `Bambu Scan.exe` is running:
- **`wshot.exe`**: Capture Wine window or full virtual desktop to BMP:
  - `build/tests/wshot.exe --list` — list visible titled top-level windows
  - `build/tests/wshot.exe /tmp/bambu_screen.bmp [title-substring]` — capture matching window (or entire virtual desktop if omitted)
- **`wuia.exe`**: Inspect and drive Qt UI via Wine UI Automation and posted Win32 input:
  - `build/tests/wuia.exe windows` — list all top-level windows (`HWND`, PID, visibility, class, rect)
  - `build/tests/wuia.exe dump [depth]` — dump UIA element tree across visible windows
  - `build/tests/wuia.exe children <hwnd-hex>` — inspect native Win32 dialog controls and combo-box items
  - `build/tests/wuia.exe invoke <name>` / `pinvoke <name>` — invoke/click first element matching `<name>` (UIA or posted click)
  - `build/tests/wuia.exe cmd <hwnd-hex> <id>` / `settext <hwnd-hex> <s>` / `move <hwnd-hex> <x> <y> <w> <h>` / `close <hwnd-hex>`
  - `build/tests/wuia.exe click <x> <y>` / `pclick <x> <y>` / `pdrag <x1> <y1> <x2> <y2>` / `phover <x> <y>` / `cursor` / `type <s>` / `key <vk-hex>` / `pkey <hwnd-hex> <vk-hex>`

Additional standalone test harnesses and utilities:
```bash
# Wine CUDA compute harness (normal and precompiled-only modes)
./tests/cudart_harness/run_wine_test.sh
./tests/cudart_harness/run_wine_test.sh --precompiled

# cudart global-lock stress (reports max latency of other threads while one thread spins in a sync); the flag must be
# the first argument, cannot be combined with --precompiled and needs BAMBUSCAN_REQUIRE_PRECOMPILED unset.
# --expect-max-spins=2.5 fails if a latency exceeds 2.5x one spin (fixed lock ~1-2x, unfair lock up to 3-10x)
./tests/cudart_harness/run_wine_test.sh --lock-stress --expect-max-spins=2.5

# Launcher CLI, socket handshake, Studio handoff, and reset regression tests
python3 tests/launcher_test.py "./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher"

# Optional reversible toggle for Bambu Scan's startup performance dialog in the local Wine install
python3 tools/suppress_performance_popup.py          # suppress
python3 tools/suppress_performance_popup.py --restore # restore
```

---

## 5. Dual-NIC & Pre-Hardware Wi-Fi Dry Run

On a dual-NIC Mac mini (`en0` Ethernet + `en1` Wi-Fi 6 `802.11ax`), verify macOS routing and `wlanapi` GUID matching before pairing with the S1.

### 5.1 Check Dual-NIC State & Subnet Isolation

```bash
# Confirm hardware ports (expect Ethernet on en0, Wi-Fi on en1)
networksetup -listallhardwareports

# Check active service priority order
networksetup -listnetworkserviceorder

# Inspect IPv4 assignments and Wi-Fi status
ifconfig en0
ifconfig en1
ipconfig getsummary en1
netstat -rn -f inet
```

Checkpoints:
1. Keep **Ethernet (`en0`)** and **Wi-Fi (`en1`)** on **non-overlapping IPv4 subnets**. If `en0` and `en1` share a subnet with the scanner or collide on default routes, scanner packets may egress `en0` instead of `en1`.
2. Ensure Wi-Fi (`en1`) is powered on (`networksetup -setairportpower en1 on`) and ready to join the S1's dedicated `BAMBU_*` AP while `en0` retains general LAN/internet connectivity if needed.
3. Confirm `wlanapi.dll` GUID matching works cleanly across both NICs:
   - `native/wlan-runtime/bs_wlan.m` populates `bsd_name` (`en1`), `description` (`Apple CoreWLAN Wi-Fi (en1) [<MAC>]`), and `hw_mac` (`hw_mac_valid = 1`).
   - `wine-dlls/wlanapi/wlanapi.c` (`resolve_iphlpapi_guid`) matches `hw_mac` against `IPHLPAPI!GetAdaptersAddresses` `PhysicalAddress` (priority 1, falling back to `bsd_name` vs. `FriendlyName`/`Description`, then `IF_TYPE_IEEE80211`) and records the Win32 `GUID` ↔ CoreWLAN `unix_guid` mapping so `scan_device.dll` (`WifiManger::GetAllWlanInterfaces`) gets the right adapter IPv4 address.

### 5.2 Automated WLAN Harness Checks (Safe, Non-Disruptive)

Build and run both the native CoreWLAN check and the Wine `wlanapi.dll` test harness:

```bash
# Build wlan_daemon, test_native_wlan, and wlan_test.exe
make -C tests/wlan_harness

# 1. Native arm64 CoreWLAN + WlanProfiles check
./tests/wlan_harness/build/test_native_wlan

# 2. Full Wine wlanapi.dll check (starts temporary wlan_daemon + Wine overlay)
./tests/wlan_harness/run_wine_test.sh
```

What `tests/wlan_harness/run_wine_test.sh` (running `wlan_test.exe`) verifies without altering live Wi-Fi:
- `WlanOpenHandle`, `WlanEnumInterfaces` (verifies `(en*` interface description), `[2b]` exact `InterfaceGuid` match in `GetAdaptersAddresses` + IPv4 resolution, `WlanQueryInterface` (`interface_state=6`, `channel_number=8`, `current_connection=7`), `WlanRegisterNotification` + `WlanScan`, `WlanGetAvailableNetworkList`, profile persistence round-trip (`WlanSetProfile` → `WlanGetProfileList` → `WlanGetProfile` → `WlanDeleteProfile`), and a negative `WlanConnect` on `__BambuScan_NonExistent_Test_SSID__` (`ERROR_NOT_FOUND=1168`).
- **Dry-run connect/disconnect mode** (supported via environment variables in `bs_wlan.m` and `wlan_test.c`—note `run_wine_test.sh` takes **no** CLI flags):
  ```bash
  # Also exercises WlanDisconnect + wlan_notification_acm_disconnected (reason 0x38001) without disassociating live Wi-Fi:
  BAMBUSCAN_WLAN_DRY_RUN=1 ./tests/wlan_harness/run_wine_test.sh
  ```
  Additionally, in `native/wlan-runtime/bs_wlan.m`, setting `BAMBUSCAN_WLAN_DRY_RUN=1` together with `BAMBUSCAN_WLAN_DRY_RUN_MATCH_SSID=<SSID>` causes `bs_cmd_connect` to return `BS_OK` immediately for `<SSID>` without changing live Wi-Fi association.

### 5.3 Optional Live Wi-Fi Hotspot Dry Run (`BAMBU_TEST_S1`)

Because `run_wine_test.sh` only performs safe non-associating checks (or dry-run disconnect), if you want to verify live `en1` association/restoration against a temporary phone or router hotspot (e.g., `BAMBU_TEST_S1`) before the S1 arrives:

```bash
# Record current SSID on en1 before switching
ORIG_SSID="$(ipconfig getsummary en1 | awk -F' : ' '/^  SSID/{print $2}')"

# Associate en1 to temporary test hotspot and verify Wine sees the new SSID + IPv4
networksetup -setairportnetwork en1 BAMBU_TEST_S1 "<test-password>"
./tests/wlan_harness/run_wine_test.sh

# Restore original Wi-Fi network
networksetup -setairportnetwork en1 "$ORIG_SSID" "<orig-password>"
```

Inside `Bambu Scan (macport).app` itself (without `BAMBUSCAN_WLAN_DRY_RUN`), `WlanConnect` triggers real CoreWLAN `scanForNetworksWithName:includeHidden:error:` and `associateToNetwork:password:error:` on `en1`, and `WlanDisconnect` calls `[iface disassociate]`.

---

## 6. Physical Bambu Lab S1 Hardware Checklist & Triage Paths

### 6.1 USB 3.1 Wired Scanning

The S1 works over USB through a Wine USB stack built in `wine-dlls/` (verified 2026-11-28 with S1 `39ED:0004`, 5 Gb/s):

- `wineusb.sys` + `wineusb.so` (IOKit): bus driver exposing a SuperSpeed root hub and `USB\VID_39ED&PID_0004\<serial>` (`Service=WinUSB`), answering the hub IOCTLs libusb uses for descriptors and speed. Only `39ED:0004` and `807C:706D` are exposed.
- `winusb.dll`: WinUSB API over the driver (Wine's is all stubs); no isochronous support.
- `setupapi.dll`: forwarding proxy to Wine's original (`setupapw.dll`) that adds `SPDRP_ENUMERATOR_NAME` and `CM_Get_Parent`, both required by libusb's WinUSB backend.
- The launcher registers the `wineusb` service on `root\wine\wineusb` (see `WineManager.applyRegistryOverrides`).

Check it without the app (same libusb 1.0.30 backend as `scan_device.dll` / `sss_io.dll`):

```bash
make -C tests/usb_harness
cp tests/usb_harness/build/usb_probe.exe "$HOME/Library/Application Support/BambuScan/WinePrefix/drive_c/"
WINEPREFIX="$HOME/Library/Application Support/BambuScan/WinePrefix" LIBUSB_DEBUG=3 \
  "dist/Bambu Scan (macport).app/Contents/Resources/wine/bin/wine" 'C:\usb_probe.exe'   # expect speed super, RESULT: PASS
```

While the app runs, `ioreg -p IOService -l -w0 -r -n "Bambu Lab S1"` shows `winedevice.exe` user clients on each interface; their `IOMemoryDescriptor` counters grow with traffic. Only one process can own the device: quit other USB tools first.

#### Infrared speckle crash reproduction

[TommyZihao's v1.2.0 test notes](https://github.com/TommyZihao/Bambu-Scan-for-Mac/blob/8a5bafe54e9989118a20f16d1613ff49a65a178f/docs/TESTING.md) describe two wired runs with texture enabled. Both logged one successful match at index 0 followed by an access fault in `stitch_glide.dll`. The published report leaves the fault offset and root cause open.

1. Start with the standard app and a new project on the wired S1. Record the app and Windows software versions, preset and lighting. Keep the object and preset fixed and repeat infrared scanning with texture on and off. Run a blue laser control. Use a fresh launch for each run and record whether pause, save and reopen succeed.
2. Before each relaunch, preserve `Logs/wine.log` and the matching `WinePrefix/drive_c/users/<username>/AppData/Local/BambuScan/Log/YYYYMMDD_HHMMSS/plugin_match_speckle.log` under the app data directory. Relaunching truncates the Wine log. Use the two files from a single infrared run together.

   ```bash
   python3 -B tools/scan_profile/speckle_triage.py \
     --wine-log /path/to/run/wine.log --speckle-log /path/to/run/plugin_match_speckle.log
   ```

3. If a fault lacks a backtrace, repeat with `open --env BAMBUSCAN_WINEDEBUG=-all,+seh,+loaddll "/Applications/Bambu Scan (macport).app"`. Check that Wine loads the packaged `vcomp140.dll` proxy. Compare the faulting module and relative offset for the same Windows build across runs. The earlier OpenMP case at `stitch_glide.dll+0xe279a` has a separate regression test in [vcomp_test.c](../tests/gui_harness/vcomp_test.c). Run it using section 4.4 if that offset recurs.

The tool summarizes complete records in the last 4 MiB of the plugin log and the last 12 MiB of Wine output. It reports an offset only for a matching top frame of the last unhandled exception. Share the summary and settings, keeping raw logs with private identifiers local.

### 6.2 Hardware-Day Wi-Fi 6 Bring-Up Sequence

1. **Pre-check**: Confirm `Bambu Scan (macport).app` launches cleanly, **Wi-Fi Location: Authorized** is active in the menu bar, `Cache/Metal/` has pre-warmed `.binarchive` files, and `en0` (Ethernet) does not conflict with the scanner AP subnet on `en1`.
2. **Power on S1**: Put the Bambu Lab S1 into wireless pairing / AP mode (broadcasting its `BAMBU_*` network).
3. **Connect & scan**: Run the scanner discovery / wireless connect flow in Bambu Scan; confirm `en1` associates (`ifconfig en1` / `ipconfig getsummary en1`), acquires an IPv4 address on the S1 subnet, and streams scan frames.
4. **Reconstruct & export**: Run mesh/point-cloud reconstruction and texture enhancement; export output to `D:\` (`SharedExports/`) or `E:\` (`UserFiles/Documents/`) and verify the exported files on macOS.
5. **Observe GPU/SR runtime**: If diagnosing compute behavior, re-run with `BAMBUSCAN_CUDA_TRACE=1 open "dist/Bambu Scan (macport).app"` and tail `Logs/engine.log` + `Logs/wine.log`.

### 6.3 Confined State & Triage Paths (`~/Library/Application Support/BambuScan/`)

| Path (under `~/Library/Application Support/BambuScan/`) | Purpose / Triage Notes |
|---|---|
| `Logs/engine.log` | `bambuscan-engine` stdout/stderr (Metal PTX/MSL JIT, `bs-ptx2msl-v8` cache hits, Super-Resolution `bs_sr`, and engine-routed logs) |
| `Logs/wine.log` | `Bambu Scan.exe` Wine stdout/stderr (`[cudart]` trace lines when `BAMBUSCAN_CUDA_TRACE=1`; `WINEDEBUG` via `BAMBUSCAN_WINEDEBUG`) |
| `Logs/wine-init.log` | Initial `wineboot -u` Wine prefix bootstrap log |
| `Logs/prewarm.log` | Automatic `bambuscan-ptx-compile` output if run during GUI startup |
| `Cache/Metal/` | `bs-ptx2msl-v8` `.binarchive`, `.msl`, and `.ptxmeta-v1` shader cache files (clear via menu bar **Clear Metal Shader Cache**) |
| `WlanProfiles/` | Saved `WLANProfile` JSON files (`0700` directory, `0600` per-profile files) |
| `SharedExports/` | Wine `D:\` drive (menu bar **Open Shared Exports Folder**; holds `torus_noisy.obj`, `sphere_cloud.asc`) |
| `UserFiles/Documents/` | Wine `E:\` and `Personal` (`Shell Folders` / `User Shell Folders`), isolated from `~/Documents` |
| `RestrictedRoot/` | Wine `Z:\` drive (enforced strictly empty) |
| `Run/` | Unix IPC sockets and PIDs: `wlan.sock` (in-process `BambuScanLauncher` CoreWLAN server), `engine.sock`, `engine.pid` |
| `WinePrefix/drive_c/BambuScan/` | Extracted Bambu Scan PE64 binaries + copied Mesa `opengl32.dll` and `libgallium_wgl.dll` (`mesa-kk/` on macOS 26+, `mesa/` fallback) |
| `WinePrefix/drive_c/Program Files/Bambu Studio/` | `bambu-studio.exe` symlink to `packaging/bambu-scan-open-studio` when native macOS Bambu Studio is installed |
| `WinePrefix/drive_c/ProgramData/BambuScan/` | Extracted offline OTA firmware archives (`$COMMONAPPDATA/BambuScan`) |

### Clean Reset (If Needed)

Back up each complete project directory under `WinePrefix/drive_c/users/<username>/Documents/BambuScan/Projects/` along with any files needed from `SharedExports/` and `UserFiles/`. Then either click **Reset / Remove App Data...** in the Bambu Scan menu bar or run:

```bash
"./dist/Bambu Scan (macport).app/Contents/MacOS/BambuScanLauncher" --reset-app-data
```
