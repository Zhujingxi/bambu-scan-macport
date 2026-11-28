# `scan_device.dll` Network, Adapter Gating & USB Static Audit

**Audit target**: Bambu Scan `01.00.00.50` Windows x64 binaries in `$HOME/Library/Application Support/BambuScan/WinePrefix/drive_c/BambuScan/` (`scan_device.dll`, `sss_io.dll`, `sss_sdk_speckle.dll`, `services.dll`, `kernels.dll`, `userinterface_b.dll`) and `/Users/jingxi/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe` (read-only NSIS 3.x header + in-RAM decompression; zero files extracted into the repo).  
**Companion document**: [docs/WLAN_AUDIT.md](file:///Users/jingxi/.t3/worktrees/bambu-scan-macport/t3-64096de3-2599d77d174bc0c8/docs/WLAN_AUDIT.md) (baseline `wlanapi.dll` IAT, `WLAN_*` struct offsets, `WLANProfile` XML template, and notification reason codes).

---

## Executive Summary

| Investigation Area | Verdict | Key Evidence / Impact |
| :--- | :--- | :--- |
| **1. Adapter Type `0` vs `1`/`2` Gating** | **No Blocker — [`native/wlan-runtime/bs_wlan.m`](file:///Users/jingxi/.t3/worktrees/bambu-scan-macport/t3-64096de3-2599d77d174bc0c8/native/wlan-runtime/bs_wlan.m) needs NO change** | `"Apple CoreWLAN Wi-Fi (en1) [MAC]"` maps to host adapter `type = 0` (`self_develop = false`). `scan_device.dll` scan/connect/disconnect do not inspect `type`; `services.dll` falls back to index `0`; `userinterface_b.dll` selects `type = 0` via `score < 4` (`score = 1` disconnected, `3` connected). Startup `CheckNetworkCardDriver()` returns `state = 0` (NOT `1`) when no MediaTek USB dongle (`0E8D/363E:7961`) is attached, so no driver install prompt is triggered. |
| **2. Network Protocol & Dual-NIC (`en0`/`en1`)** | **Disjoint subnets work cleanly; same-subnet collision is a routing risk** | Discovery uses UDP `32001`/`32002` (`scan_device.dll`) and `32003`/`32004` (`sss_io.dll`), `SO_BROADCAST`, and `WSARecvMsg` (`0xC8000006` `SIO_GET_EXTENSION_FUNCTION_POINTER` + `WSAID_WSARECVMSG`) to record `local_ip`, then explicitly `bind()`s all 4 post-discovery TCP channels (cmd, data, heartbeat, probe) to `local_ip`. Separate `en0`/`en1` subnets isolate traffic cleanly even when `en0` holds the default route. |
| **3. USB 3.1 Wired Mode & Driver Stack** | **Working via the `wine-dlls` USB stack (wineusb.sys / winusb.dll / setupapi proxy), see HARDWARE_TEST_CHECKLIST §6.1** | Zero PE imports of `winusb.dll`/`libusb*.dll`/`setupapi.dll` in `scan_device.dll` or `sss_io.dll` — instead both **statically link `libusb`** (dynamically loading `SetupAPI`, `Cfgmgr32`, `WinUSB`, `libusbK`, `libusb0`, `UsbDk`), target VID/PID `(0x39ED, 0x0004)` and `(0x807C, 0x706D)`, require 3 vendor-specific (`0xFF`) interfaces / 5 bulk endpoints, and enforce `libusb_get_device_speed() >= 4` (SuperSpeed). |

---

## 1. Wi-Fi Adapter Type Gating (`0` vs MediaTek `1` / Realtek `2`)

### 1.1 Struct Storage & Classification in `scan_device.dll`

`WifiManger::GetAllWlanInterfaces` (`scan_device.dll` `0x18017f090..0x18017f912`) enumerates WLAN interfaces via `WlanEnumInterfaces` (`0x18017f106`, stride `0x214`), queries current connection attributes via `WlanQueryInterface` (`0x18017f309` / `0x180182750`), resolves PnP instance IDs (`GetDeviceInstanceIdByNetCfgId` `0x18017f366`), and populates IPv4 addresses via `IPHLPAPI.DLL!GetAdaptersAddresses` (`0x18017f37c -> 0x18017fe20`).

Each interface is stored in a `0xa0` (160-byte) record:

| Offset | Type | Field | Notes |
| :--- | :--- | :--- | :--- |
| `+0x00` | `std::string` (32 B) | `name` / description | UTF-8 converted from `WLAN_INTERFACE_INFO.strInterfaceDescription` |
| **`+0x20`** | **`DWORD` (4 B)** | **`adapter_type`** | **Initialized to `0` (`0x18017f160`), set to `1` (MediaTek) or `2` (Realtek)** |
| `+0x28` | `std::string` (32 B) | `guid_str` | `{GUID}` string |
| `+0x48` | `uint8_t` | `connected` | `isState == wlan_interface_state_connected` |
| `+0x4c..+0x5f` | 16 B | raw / MAC bytes | Populated alongside interface metadata |
| `+0x60` | `std::string` (32 B) | `ssid` | Active connected SSID from `WlanQueryInterface` |
| `+0x80` | `std::string` (32 B) | `ipv4` | Non-loopback IPv4 string from `GetAdaptersAddresses` |

Classification logic inside `GetAllWlanInterfaces` inspects UTF-16LE `strInterfaceDescription` and PnP device ID substrings:
- **`1` (MediaTek / "self-develop" house card)** at `0x18017f5f0`: matches UTF-16LE `L"0E8D"` or `L"363E"` (vendor IDs), OR `L"7961"` (PID).
- **`2` (Realtek)** at `0x18017f691`: matches UTF-16LE `L"0BDA"` or `L"B812"`.
- **`0` (Default / Generic)** at `0x18017f160`: assigned whenever none of those five tokens appear.

**Exact value for macOS CoreWLAN shim**: In [`native/wlan-runtime/bs_wlan.m`](file:///Users/jingxi/.t3/worktrees/bambu-scan-macport/t3-64096de3-2599d77d174bc0c8/native/wlan-runtime/bs_wlan.m#L364-L368), `bs_fill_interface_wire` formats `strInterfaceDescription` as `"Apple CoreWLAN Wi-Fi (<bsd>) [<MAC>]"` (or `"Apple CoreWLAN Wi-Fi (<bsd>)"`). Neither format contains `0E8D`, `363E`, `7961`, `0BDA`, or `B812`, so `GetAllWlanInterfaces` unconditionally assigns **`adapter_type = 0`**.

### 1.2 End-to-End Propagation & Caller Trace

#### `scan_device.dll`
- **`ScanWiFi`** (`0x180180710`), **`ConnectWifiByInterface`** (`0x18017dd80`), **`DisconnectWifiByInterface`** (`0x18017e540`): Match adapters by interface name / GUID only. **Zero reads or checks of `+0x20` (`adapter_type`)**.
- **`WifiManger::CheckNetworkCardDriver`** (`0x18017c730..0x18017ca67`, source `wifi_manger.cpp` at `0x1803b89d8`):
  1. Writes `*(uint64_t*)out_err = 0x100030200` (`0x18017c762`).
  2. Calls `libusb_init` (`0x18017c77b`) and `libusb_get_device_list` (`0x18017c83b`), scanning descriptors for `idProduct == 0x7961` AND (`idVendor == 0x363e` OR `idVendor == 0x0e8d`) (`0x18017c9a6..0x18017c9c2`).
  3. If **no** matching USB dongle is present (`0x18017c9d0 -> 0x18017ca2e`), leaves `0x100030200` in `*out_err` and returns **`false`**.
  4. Only if a matching USB dongle **is** present (`0x18017c9d2`), clears `*out_err = 0`, calls `GetAllWlanInterfaces()` (`0x18017c9e6`), and checks `DWORD PTR [rax - 0x80] == 1` (`adapter_type == 1` at `0x18017ca00`), returning **`true`** if found or **`false`** (with `*out_err = 0`) if the MT7961U driver is missing/unbound.

#### `sss_sdk_speckle.dll`
- **`sss_sdk_get_all_wlan_interfaces_info_ext`** / **`sss_sdk_get_all_wlan_interfaces`** (`0x18087ad20` / `0x18087abe0`): Propagate the adapter type (`0`/`1`/`2`) from `scan_device.dll` into the SDK interface array without filtering out `0`.
- **`sss_sdk_check_network_card_driver`** (`0x18085f250 -> 0x18074e050 -> 0x18017db60`): Calls `WifiManger::CheckNetworkCardDriver` (`0x18017dc16`) and passes non-zero errors to `0x1808edcd0`, which maps `scan_device` code **`0x100030200`** (`0x1808edd0e`) to SDK error **`0x10003001d`** (`'self net card not found'` at `0x18109f930` / `0x18109f7f0`).
- **Separate Scanner-Side Enum (`DeviceWifiNetCardType`)**: `sss_sdk_set_wifi_info` (`0x1808a8fc0 -> 0x18076aea0 -> 0x1801887c0`) logs `'Wi-Fi net card type {} is not supported'` (`0x181035768`) when `count > 1` and `[rdi+0x4]` is neither `1` nor `2`. Trace through `userinterface_b.dll` (`0x180a7efb4..0x180a7efc1`, IAT `0x1872608c8`) -> `kernels.dll::DeviceSetting::SetWifiInfo` (`0x1800098fe -> 0x1801e6f00`) -> `services.dll::DeviceService::SetWifiInfo` (`0x1800026da -> 0x1800a49c0`) confirms this is `enum DeviceWifiNetCardType` describing the **scanner's internal Wi-Fi module(s)**, independent of the host PC's `GetAllWlanInterfaces` adapter type.

#### `services.dll` & `kernels.dll`
- **`DeviceManager::GetAllWlanInterfaces`** (`services.dll` `0x18000130c -> 0x180086030`, loop `0x180086177..0x1800861ea`): Iterates `0x58`-byte SDK adapter structs checking `BYTE [rcx-0x30] == 0` and `(DWORD [rcx] - 1) <= 1` (prefers adapter type `1` or `2`). If none match (all adapters have `type = 0`), it leaves `*arg4` untouched and **falls back cleanly to `ebx = 0` (index `0`)** before calling `sss_sdk_get_all_wifi_list` (`0x1800861ea`).
- **`DeviceService::GetAllWifiList`** (`services.dll` `0x1800023bf -> 0x180098650`): When given `netcard_name`, queries that interface directly (`0x1800986a6`); otherwise enumerates `GetWlanInterfaceInfos` and filters for `'BAMBU_'` (`0x180098a54 -> 0x1801ca60c`) with **no `type == 0` rejection**.
- **`IsConnectWirelessDeviceUseHouseCard`** (`services.dll` `0x18009dbd0`): Dead/unreferenced helper — 0 callers in `services.dll` or `kernels.dll`, and not imported by `userinterface_b.dll`.
- **`SdkService::CheckNetworkCardDriver`** (`services.dll` `0x180002342 -> 0x180118340..0x180118461`), forwarded verbatim by `kernels.dll::KernelDevice::CheckNetworkCardDriver` (`0x18001719d -> 0x1802de500..0x1802de60e`), returns `NetworkCardDriverState`:

| State | Condition (`services.dll 0x18011834e..0x180118455`) | Meaning |
| :--- | :--- | :--- |
| **`0`** | `sss_sdk_check_network_card_driver() == false` **AND** `sss_sdk_getlasterror() == 0x10003001d` (`0x18011844a`) | **Official MT7961U USB dongle not inserted (`self net card not found`)** — normal state on macOS CoreWLAN! |
| **`1`** | `sss_sdk_check_network_card_driver() == false` **AND** `sss_sdk_getlasterror() != 0x10003001d` (`0x18011844e`) | Official MT7961U USB dongle detected via `libusb`, **but `type == 1` WLAN driver missing** |
| **`2`** | `sss_sdk_check_network_card_driver() == true` (`0x18011843e`) | Official MT7961U USB dongle inserted **and** `type == 1` WLAN interface active |
| **`3`** | `m_sdk == nullptr` (`0x18011838c`) | SDK not initialized |

#### `userinterface_b.dll`
`userinterface_b.dll` maps each `KernelWlanInterfaceInfo` (`0x48` bytes: `+0x40 bool self_develop = (type == 1)`, `+0x41 bool connected`) inside `LoadWlanInterfaces` (`0x180a75200..0x180a75820`) and selects `recommended_index` (`0x180a981e0`):

- **Selection / Scoring (`0x180a981e0`)**: Initializes `best_score = 4` (`r10d = 4`) and minimizes `score = (connected ? 2 : 0) + (!self_develop ? 1 : 0)`:
  - `0`: Disconnected MediaTek (`self_develop = true`, `connected = false`)
  - **`1`: Disconnected generic/Realtek (`self_develop = false`, `connected = false`) — e.g. macOS `en1` (`type = 0`)**
  - `2`: Connected MediaTek (`self_develop = true`, `connected = true`)
  - **`3`: Connected generic/Realtek (`self_develop = false`, `connected = true`) — e.g. macOS `en1` (`type = 0`)**
  
  Because `0, 1, 2, 3 < 4`, **`type = 0` passes scoring and becomes `selected`** whenever no lower-scored MediaTek adapter is present.
- **`GetWlanInterfaceInfos` callers (`0x18033f4f6`, `0x180a7a7aa`, `0x180a7a918`, `0x180a9e643`)**: Compare interface names or check `WlanOpenHandle` Windows Location permission errors (`0x1811231a0`); **none reject or skip `self_develop == false` (`type = 0`)**.
- **`NetworkCardDriverController` (`0x18046c730`, `0x18046f500`, `0x18046fc20`, `0x18047064c`)**:
  - Evaluates `driver_missing = (KernelDevice::CheckNetworkCardDriver() == 1)` (`0x18046c737..0x18046c740: cmp eax, 1; sete al`).
  - Only when `driver_missing == true` (`state == 1`) AND `prompt_allowed == true` (`[rcx+0x21] != 0`) does `TryShowNetworkCardDriverPrompt` (`0x18046f500`) show the prompt offering `pnputil` installation of `../Drivers/Scanology WiFiCard/mtkwl6eux.inf`.
  - On macOS CoreWLAN (`en1`, `type = 0`, no USB MT7961U), `CheckNetworkCardDriver()` returns **`0`**, so `driver_missing == false` and **no driver installation modal is triggered**. (The UI merely marks `self_develop = false` in adapter metadata `[WirelessAdapter] item name: {}, self_develop: {}, connected: {}`, never blocking scan, connect, AP telemetry, or frame streaming.)

### 1.3 Verdict on `native/wlan-runtime/bs_wlan.m`

**No change is required in [`native/wlan-runtime/bs_wlan.m`](file:///Users/jingxi/.t3/worktrees/bambu-scan-macport/t3-64096de3-2599d77d174bc0c8/native/wlan-runtime/bs_wlan.m).** Assigning `adapter_type = 0` to `"Apple CoreWLAN Wi-Fi (en1) [MAC]"` is accepted cleanly by `scan_device.dll`, `sss_sdk_speckle.dll`, `services.dll`, `kernels.dll`, and `userinterface_b.dll`, without triggering `CheckNetworkCardDriver`'s driver prompt or rejecting enumeration/scan/connect/streaming. Spoofing `0E8D`/`7961` in `strInterfaceDescription` is unnecessary and discouraged unless a future firmware/app release explicitly alters `GetAllWlanInterfaces` or `recommended_index` gating.

---

## 2. Scanner Network Protocol, Subnets & Dual-NIC (`en0`/`en1`) Routing

### 2.1 Socket & Adapter Enumeration Imports

Ordinal mappings below were verified directly against the export tables of Wine's `ws2_32.dll` and `wsock32.dll` in the prefix (`drive_c/windows/system32/`):

| Binary | Imported Network DLLs | Key Resolved Calls & IAT Slots |
| :--- | :--- | :--- |
| **`scan_device.dll`** | `IPHLPAPI.DLL`, `wlanapi.dll`, `WSOCK32.dll`, `WS2_32.dll` | `GetAdaptersAddresses` (`0x1803a90e0`), `WSOCK32` (`bind` `0x1803a9b10`, `htons` `0x1803a9b18`, `inet_addr` `0x1803a9ae8`, `ntohl` `0x1803a9ad8`, `htonl` `0x1803a9a90`, `setsockopt` `0x1803a9aa8`, `sendto` `0x1803a9ad0`, `closesocket` `0x1803a9af8`, `WSAGetLastError` `0x1803a9af0`), `WS2_32` (`WSAIoctl` `0x1803a9a40`, `WSASendTo` `0x1803a9a28`, `WSASocketW` `0x1803a9a68`, `WSASend` `0x1803a9a78`, `WSARecv` `0x1803a9a80`, `inet_ntop` `0x1803a9a48`) |
| **`sss_io.dll`** | `WS2_32.dll`, `MSWSOCK.dll`, `IPHLPAPI.DLL` | `WS2_32` (`WSASocketW` `0x180210998`, `bind` `0x1802108d8`, `setsockopt` `0x1802109e0`, `ioctlsocket` `0x180210920`, `WSAIoctl` `0x180210958`, `WSASendTo` `0x1802109a0`, `WSARecvFrom` `0x1802109b0`, `inet_pton` `0x1802108e0`, `inet_ntop` `0x1802108f0`), `IPHLPAPI.DLL` (`IcmpCreateFile` `0x1802100c0`, `IcmpCloseHandle` `0x1802100c8`, `IcmpSendEcho` `0x1802100d0`) |
| **`userinterface_b.dll`** | `IPHLPAPI.DLL`, `wlanapi.dll`, `Qt6Network.dll` | `GetAdaptersInfo` (`0x187255000`); `Qt6Network.dll` handles higher-level IP/HTTP via `IPHLPAPI` + `WINHTTP` + `WS2_32` |

### 2.2 Hardcoded IPs, Netmasks, Ports & Socket Options

Neither `scan_device.dll`, `sss_io.dll`, nor `userinterface_b.dll` hardcodes a static scanner AP gateway/device IPv4 address (no `192.168.x.1` or `10.x.x.x` constants appear in binaries; scanner IPv4s are discovered dynamically or assigned during discovery). Observed hardcoded network literals and ports:

| Item | Value / Symbol | Location & Role |
| :--- | :--- | :--- |
| Loopback filter | `"127."` | `scan_device.dll 0x18020075a` (`0x1803ca680`): skipped when `NetworkSearcher` enumerates IPv4 adapters via `GetAdaptersAddresses(AF_INET=2, ...)` (`0x1802006cb`) |
| Local wakeup pair | `127.0.0.1` (`0x7f000001`) | `sss_io.dll::ProtoClientTcp::Connect` (`0x1800efe40`, `0x1800efefe`): ASIO/select wakeup loopback TCP socketpair |
| Broadcast fallback | `"255.255.255.255"` | `scan_device.dll 0x1802049f7` (`0x1803ca310`) & `sss_io.dll 0x1800d2247` (`0x180213c68`): global UDP broadcast target fallback |
| Default netmask | `"255.255.255.0"` | `sss_io.dll::DeviceDiscovererImp` (`0x1800cfde0`, `0x180214268`), logged alongside `'allocate ip {} to {} subnet_mask {}'` (`0x180214278`) |
| Discovery UDP TX | **Port `32001`** (`0x7d01`) | `scan_device.dll::NetworkSearcher::SendBroadcastMessage` (`0x1801ffa47`) broadcasts from each enumerated non-loopback IPv4 adapter (`SO_BROADCAST = 0x20` at `0x180200544`) |
| Discovery UDP RX | **Port `32002`** (`0x7d02`) | `scan_device.dll::NetworkSearcher::CreateSocket` (`0x180202c6c`): sets `SO_RCVTIMEO = 1500 ms` (`0x5dc`), `SO_REUSEADDR = 1`, binds `0.0.0.0:32002` (`WSOCK32!bind`), and queries `WSARecvMsg` (`WSAIoctl(0xC8000006, WSAID_WSARECVMSG={f689d7c8-6f1f-436b-8a53-e54fe351c322})` at `0x180202ea7..0x180202f1d`) to read `local_ip` of the receiving NIC (`'discoverer udp sn {} local_ip {}'`) |
| `sss_io` Discovery UDP | **Ports `32003` / `32004`** (`0x7d047d03`) | `scan_device.dll::DeviceDiscovererCreateInfo` (`0x1801f637c`) passes `32003` & `32004` into `sss_io.dll` (`BroadcastService::UpdateSockets` `0x1800a4ba0..0x1800a5120`, `DeviceDiscovererImp::SearchUdp` `0x1800d21b0..0x1800d24f1`), which binds per-interface `WSASocketW(2, 2, 17)` (`SO_REUSEADDR`, `SO_BROADCAST`) and queries `WSARecvMsg` (`0xC8000006` at `0x1800ce6a6..0x1800ce6ff`) |
| Post-discovery TCP | **Dynamic ports** (`[rdi+0xd0]`) | `scan_device.dll` establishes 4 TCP channel types to scanner IP `[rdi+0xf8]`: **cmd** (`0x1802165c0`), **heartbeat** (`0x180216c40`), **probe** (`0x1802171cd`), and **data** (`0x180217660`). Outgoing TCP sockets (`cmd`/`heartbeat`/`data`) explicitly call `WSOCK32!bind` (`0x180216649`, `0x180216c79`, `0x1802176b9`) to bind the local endpoint to `local_ip` before connecting. |
| OTA WLAN Reset | `ipconfig /release` | `userinterface_b.dll` (`DeviceFirmwareManager.cpp` `0x18033f7e8..0x18033f812`) runs `ipconfig /release` at `install_progress_100` (`0x1810603c0`). |

**Socket binding observation**: Neither `scan_device.dll` nor `sss_io.dll` uses Linux-only `SO_BINDTODEVICE` or `IP_MULTICAST_IF`. Multi-NIC steering is performed entirely at the Winsock layer by:
1. Enumerating every non-loopback IPv4 adapter via `GetAdaptersAddresses` (`0x18017fe20` in `WifiManger` and `0x1802006cb` in `NetworkSearcher`) and `BroadcastService::UpdateSockets`.
2. Sending broadcasts from each interface IP and capturing the receiving `local_ip` via `WSARecvMsg` packet info.
3. Explicitly calling `bind(local_ip, 0)` on the 4 outgoing TCP sockets (`cmd`, `heartbeat`, `probe`, `data`).

### 2.3 Dual-NIC (`en0` Ethernet + `en1` Wi-Fi) Routing on macOS + Wine

- **Case A — Distinct subnets (typical: `en0` LAN e.g. `192.168.1.x/24` with default route `0.0.0.0/0`, `en1` S1 AP on a separate subnet e.g. `192.168.10.x/24` or `172.16.x.x/24`)**:  
  **No routing conflict.** Even though `en0` wins macOS's default route (`0.0.0.0/0`), `NetworkSearcher` / `BroadcastService` broadcasts on every non-loopback IPv4 NIC (`en1` receives the S1 reply), `WSARecvMsg` captures `en1`'s IP as `local_ip`, and `scan_device.dll` binds all 4 TCP channels to `en1`'s IPv4. Because macOS routes the S1 subnet prefix directly via `en1` (on-link subnet route), traffic stays on `en1` without touching `en0`.
- **Case B — Shared / overlapping subnets (`en0` and `en1` both assigned e.g. `192.168.1.0/24`)**:  
  **Routing conflict on macOS.** BSD routing selects the highest-priority network service (`en0` Ethernet > `en1` Wi-Fi by default) for the shared `/24` prefix even when a socket calls `bind(en1_ip)`, unless `IP_BOUND_IF` is set at the macOS socket level. Ensure `en0` and the S1 AP / `en1` never share the same IPv4 subnet. (Also note: `ipconfig /release` on OTA completion at `0x18033f7e8` should be kept isolated from `en0` if ever exercised.)

---

## 3. USB 3.1 Wired Protocol & NSIS `$INSTDIR/Drivers` Inventory

> **2026-11-28 update:** approach 1 below is implemented in `wine-dlls/wineusb`, `wine-dlls/winusb` and `wine-dlls/setupapi`; the app connects to a real S1 over USB at SuperSpeed. The device presents 4 vendor interfaces (Camera Control / Event / Stream + one unnamed) with 7 bulk endpoints (`01/81`, `02/82`, `83`, `03/84`, 1024-byte max packet), not 3 interfaces / 5 endpoints.

### 3.1 In-RAM NSIS 3.x Installer Inventory (`/Users/jingxi/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe`)

Parsed read-only in memory via the NSIS 3.x parser from [`tools/extract_bambuscan_nsis.py`](file:///Users/jingxi/.t3/worktrees/bambu-scan-macport/t3-64096de3-2599d77d174bc0c8/tools/extract_bambuscan_nsis.py) without extracting any driver binaries to disk:

- **Top-level `$OUTDIR` groups**:
  - `$COMMONAPPDATA/BambuScan/Firmware/1.1.0.0`: 2 files, `370,545,360` bytes
  - `$INSTDIR`: 13 files, `343,473` bytes
  - `$INSTDIR/Bambu Scan`: 399 files, `1,623,146,728` bytes (4 `.exe` files: `Bambu Scan Launcher.exe` 912,416 B, `Bambu Scan Preheat.exe` 125,472 B, `Bambu Scan.exe` 5,451,296 B, `crashpad_handler.exe` 562,720 B; zero `.inf`/`.sys`/`.cat` driver files inside `$INSTDIR/Bambu Scan`)
  - `$INSTDIR/Drivers`: **9 files, `5,485,824` bytes**
  - `$INSTDIR/TempFile`: **37 files, `71,107,922` bytes**

#### `$INSTDIR/Drivers` (9 files, 5,485,824 bytes)

| Path inside Installer | Uncompressed Size (bytes) |
| :--- | ---: |
| `$INSTDIR/Drivers/Scanology WiFiCard/WIFI_MT7961U_patch_mcu_1_2_hdr.bin` | 92,192 |
| `$INSTDIR/Drivers/Scanology WiFiCard/WIFI_RAM_CODE_MT7961U_1.bin` | 659,632 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkihvux.dll` | 535,584 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkwl1_2u.dat` | 898,192 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkwl1u.dat` | 1,223,632 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkwl6eux.cat` | 19,370 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkwl6eux.inf` | 131,014 |
| `$INSTDIR/Drivers/Scanology WiFiCard/mtkwl6eux.sys` | 1,390,624 |
| `$INSTDIR/Drivers/Scanology WiFiCard/signed_mtkihvux.dll` | 535,584 |

`mtkwl6eux.inf` metadata: `Provider = MediaTek`, `DriverVer = 09/13/2023, 1.0.00.119`, matching `USB\VID_0846&PID_9060` (Netgear A8000), `USB\VID_0E8D&PID_7961`, and `USB\VID_363E&PID_7961` (plus `REV_0100`, `MI_00`, `MI_03` variants).

#### `$INSTDIR/TempFile` (37 files, 71,107,922 bytes)

| Category | Path inside Installer | Uncompressed Size (bytes) |
| :--- | :--- | ---: |
| **FTDI VCP Installer** | `$INSTDIR/TempFile/Driven/VCP_V1.5.0_Setup_W7_x64_64bits.exe` | 6,906,109 |
| **FTDI CDM Root (2.12.28)** | `$INSTDIR/TempFile/Driven/CDM/ftd2xx.h` | 40,993 |
| | `$INSTDIR/TempFile/Driven/CDM/ftdibus.cat` | 18,798 |
| | `$INSTDIR/TempFile/Driven/CDM/ftdibus.inf` | 25,872 |
| | `$INSTDIR/TempFile/Driven/CDM/ftdiport.cat` | 17,974 |
| | `$INSTDIR/TempFile/Driven/CDM/ftdiport.inf` | 16,486 |
| **FTDI CDM Static Libs** | `$INSTDIR/TempFile/Driven/CDM/Static/amd64/ftd2xx.lib` | 1,129,626 |
| | `$INSTDIR/TempFile/Driven/CDM/Static/i386/ftd2xx.lib` | 1,027,798 |
| **FTDI CDM `amd64`** | `$INSTDIR/TempFile/Driven/CDM/amd64/ftbusui.dll` | 168,112 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftcserco.dll` | 74,968 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftd2xx.lib` | 20,260 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftd2xx64.dll` | 314,552 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftdibus.sys` | 129,448 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftlang.dll` | 274,616 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftser2k.sys` | 89,792 |
| | `$INSTDIR/TempFile/Driven/CDM/amd64/ftserui2.dll` | 65,240 |
| **FTDI CDM `i386`** | `$INSTDIR/TempFile/Driven/CDM/i386/ftbusui.dll` | 155,832 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftcserco.dll` | 78,552 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftd2xx.dll` | 271,672 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftd2xx.lib` | 22,190 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftdibus.sys` | 105,200 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftlang.dll` | 254,264 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftser2k.sys` | 75,896 |
| | `$INSTDIR/TempFile/Driven/CDM/i386/ftserui2.dll` | 63,192 |
| **CopyDriver Helper** | `$INSTDIR/TempFile/Driven/CopyDriver/CopyDriver.exe` | 19,456 |
| | `$INSTDIR/TempFile/Driven/CopyDriver/vcruntime140.dll` | 94,072 |
| | `$INSTDIR/TempFile/Driven/CopyDriver/vcruntime140_1.dll` | 36,744 |
| | `$INSTDIR/TempFile/Driven/CopyDriver/vcruntime140_1d.dll` | 52,608 |
| | `$INSTDIR/TempFile/Driven/CopyDriver/vcruntime140_clr0400.dll` | 87,296 |
| | `$INSTDIR/TempFile/Driven/CopyDriver/vcruntime140d.dll` | 161,152 |
| **Nimble Camera Driver** | `$INSTDIR/TempFile/Driven/NimbleCameraDriver/CameraDriverInstaller.exe` | 3,951,104 |
| | `$INSTDIR/TempFile/Driven/NimbleCameraDriver/Qt5Core.dll` | 6,193,272 |
| | `$INSTDIR/TempFile/Driven/NimbleCameraDriver/Qt5Xml.dll` | 195,192 |
| | `$INSTDIR/TempFile/Driven/NimbleCameraDriver/README.txt` (E-SafeNet locked) | 568 |
| **VC++ Redists** | `$INSTDIR/TempFile/Driven/Prerequisites/Visual C++ Redistributable for Visual Studio 2017/vc_redist.x64.exe` | 15,329,280 |
| | `$INSTDIR/TempFile/Driven/Prerequisites/Visual C++ Redistributable for Visual Studio 2019/vc_redist.x64.exe` | 15,080,792 |
| | `$INSTDIR/TempFile/Driven/Prerequisites/Visual C++ Redistributable for Visual Studio 2022/VC_redist.x64.exe` | 18,558,944 |

- `ftdibus.inf` (`Class=USB`) and `ftdiport.inf` (`Class=Ports`) are standard FTDI CDM `2.12.28` (`08/16/2017`) drivers matching `USB\VID_0403` PIDs (`6001`, `6010`, `6011`, `6014`, `6015`, `601B`, `601C`, `0FEC`, `6031`..`603A`, `603E`, `0000`).
- `CameraDriverInstaller.exe` contains Qt resource `:/ProductList.xml` listing:
  - `<Device name="TrackScan-Sharp49">`: `VID 04b4`, `PID 00f0`, manufacturer `SCANTECH(HANGZHOU)`, driver type **`CyUSB`**
  - `<Device name="NimbleTrack">`: `VID 807c`, `PID 706d`, manufacturer `SCANTECH(HANGZHOU)`, driver type **`WinUSB`**

### 3.2 PE Import Audit Across `BambuScan/*.{dll,exe}`

Inspecting `x86_64-w64-mingw32-objdump -p` across every binary in `WinePrefix/drive_c/BambuScan/` shows:
- **Zero direct PE imports** of `winusb.dll`, `libusb*.dll`, `setupapi.dll`, `cyapi.dll`, or `ftd3xx.dll` in `scan_device.dll`, `sss_io.dll`, `sss_sdk_speckle.dll`, `services.dll`, `kernels.dll`, or `userinterface_b.dll`.
- `OpenCL.dll` imports `CFGMGR32.dll` (`CM_Locate_DevNodeW`, `CM_Get_Device_ID_ListW`, etc.) for OpenCL GPU/ICD enumeration.
- `opencv_videoio412.dll` imports `MF.dll` (`MFEnumDeviceSources`), `MFPlat.DLL`, and `MFReadWrite.dll` (Media Foundation video backend for OpenCV, not scanner USB transport).
- **Dynamic Windows USB backend inside statically linked `libusb`**: Both `scan_device.dll` and `sss_io.dll` embed identical Windows `libusb` strings showing runtime `LoadLibrary` / symbol lookup of `SetupAPI`, `Cfgmgr32`, `WinUSB`, `libusbK`, `libusb0`, and `UsbDk` (`USBD_STATUS 0x%08lx translated to LIBUSB_TRANSFER_ERROR`, `interface %d is not managed by WinUSB, cannot set RAW_IO`).

### 3.3 USB 3.1 Wired & Serial Protocol Architecture

1. **Enumerated VID/PID Pairs**:
   - `scan_device.dll` `DeviceDiscovererCreateInfo` (`0x1801f66f8..0x1801f6716`) populates `(0x39ED, 0x0004)` and `(0x807C, 0x706D)`.
   - `sss_io.dll::UsbSearcher::FindUsbDevice` (`0x18010e2e0..0x18010e580`) filters USB devices by `bInterfaceClass == 0xFF` (Vendor Specific) and string descriptors matching `SCANTECH` / `BambuLab`.
2. **USB Configuration & Endpoint Topology (`sss_io.dll`)**:
   - `FindValidUsbConfig` (`0x18010f200..0x18010f9b3`) enforces **3 vendor-specific (`0xFF`) interfaces** and **all 5 bulk endpoints**:
     - Interface `0`: Command IN / OUT (2 endpoints)
     - Interface `1`: Event IN / OUT (2 endpoints)
     - Interface `2`: Stream IN (1 high-throughput frame/point-cloud endpoint)
   - `ProtoClientUsb::Init` (`0x1800f66e0..0x1800f68a0`, `0x1800f72c0..0x1800f761b`, `0x1800fa200..0x1800fa310`) calls `libusb_set_configuration`, claims all 3 interfaces (`libusb_claim_interface`), selects alternate setting `0`, calls `libusb_clear_halt` on all 5 endpoints, and pumps async transfers (`libusb_alloc_transfer`, `libusb_submit_transfer`, `libusb_handle_events_timeout_completed`).
3. **Mandatory USB 3.0 SuperSpeed Gate (`scan_device.dll`)**:
   - `0x1802271cf..0x180227280`, `0x1800dd870..0x1800dd9fd`, `0x180117c00..0x180117d05`: calls `libusb_get_device_speed` (`0x18008ef40`), logs `"usb speed code is {}, sn {}, usb3.0' code >= 4"` (`0x1803cca20`), and accepts **only** `speed == 4` (`LIBUSB_SPEED_SUPER`) or `speed == 5` (`LIBUSB_SPEED_SUPER_PLUS`). Any USB 2.0 connection (`speed < 4`) is rejected with `'not usb3.0 port, sn: {}'` (`0x1803add28` at `0x1800dd9f1` / `0x180117cb4`).
4. **Serial Port Auxiliary Control (`scan_device.dll`)**:
   - `SerialPortSearcher` (`0x1802051b5`, `serial_port_searcher.cpp` `0x1803cabb0`) and `ScanSerialPort` (`0x1802206a0`, `scan_serial_port.cpp` `0x1803cc1e0`) open `\\.\COM<N>` ports (corresponding to FTDI VCP/CDM `VID_0403` drivers), send a handshake/secret key and heartbeat, and verify scanner identity (`'this device {} may not from scantech!'` `0x1803cc230`).

### 3.4 Requirements for Future USB 3.1 Wired Support on macOS / Wine

Because `scan_device.dll` and `sss_io.dll` **statically link** Windows `libusb` (so an external `libusb-1.0.dll` override does not intercept them) and depend on Windows `SetupAPI` + `Cfgmgr32` + `WinUSB` (`WinUsb_Initialize`, `WinUsb_ReadPipe`/`WritePipe`, `RAW_IO`) plus Windows HCD SuperSpeed IOCTLs (`libusb_get_device_speed() >= 4`), stock Wine on macOS cannot run wired USB 3.1 mode out of the box. Future support requires one of two approaches:

1. **Wine WinUSB + SetupAPI/HCD User-Space Implementation**: Implement Wine-compatible `winusb.dll`, `setupapi.dll` USB device-interface enumeration, and `USB_NODE_CONNECTION_INFORMATION_EX` speed reporting backed by macOS `IOKit` / `IOUSBHost` (`IOUSBLib`), supporting multi-interface (`0`/`1`/`2`) claiming across all 5 endpoints and reporting SuperSpeed (`>= 4`), plus Wine `COM<N>` -> `/dev/cu.usbserial-*` mapping if FTDI serial is used; **or**
2. **Transport Hook / Native Bridge (recommended if WinUSB emulation proves brittle)**: Hook `sss_io.dll` / `scan_device.dll` `UsbSearcher` + `ProtoClientUsb` + `libusb_get_device_speed` inside Wine to delegate USB device discovery and 5-endpoint async bulk transfers to a native macOS `libusb`/`IOUSBHost` helper (or tunnel `ProtoClientUsb` over `ProtoClientTcp` if the firmware/protocol frames align), preserving macOS native `RAW_IO`-equivalent streaming throughput without kernel kexts.
