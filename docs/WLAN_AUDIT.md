# Bambu Scan `wlanapi.dll` Disassembly Audit

Audit target: `~/Library/Application Support/BambuScan/ExtractedApp/` (`Bambu Scan 01.00.00.50`).

## 1. Imported Modules and `wlanapi.dll` Function Inventory

Scanning every `.dll` and `.exe` in `ExtractedApp/` reveals that **exactly two** PE64 binaries import `wlanapi.dll` (and no binary loads it dynamically via `LoadLibrary`/`GetProcAddress`):

1. **`scan_device.dll`** (11 imports, IAT RVAs `0x3a9fc8`..`0x3aa018`, thunk stubs `0x18038d279`..`0x18038d2b5`):
   - `WlanEnumInterfaces` (hint 138)
   - `WlanQueryInterface` (hint 221)
   - `WlanCloseHandle` (hint 127)
   - `WlanOpenHandle` (hint 198)
   - `WlanConnect` (hint 128)
   - `WlanDisconnect` (hint 134)
   - `WlanRegisterNotification` (hint 228)
   - `WlanSetProfile` (hint 240)
   - `WlanGetAvailableNetworkList` (hint 143)
   - `WlanScan` (hint 233)
   - `WlanFreeMemory` (hint 140)

2. **`userinterface_b.dll`** (9 imports, IAT RVAs `0x7261420`..`0x7261460`, thunk stubs `0x180bce600`..`0x180bce630`):
   - `WlanFreeMemory` (hint 140)
   - `WlanGetProfileList` (hint 155)
   - `WlanDeleteProfile` (hint 132)
   - `WlanGetProfile` (hint 150)
   - `WlanDisconnect` (hint 134)
   - `WlanEnumInterfaces` (hint 138)
   - `WlanCloseHandle` (hint 127)
   - `WlanOpenHandle` (hint 198)
   - `WlanQueryInterface` (hint 222)

Combined, these account for all **14** required `wlanapi.dll` exports.

---

## 2. Call-Site Disassembly Findings

### 2.1 `scan_device.dll` (`D:\.conan\511a54\1\platforms\windows\wifi_manger.cpp`)

| Function Address Range | C++ Method / Symbol (from log strings) | `Wlan*` Calls & Exact Parameters |
|---|---|---|
| `0x18017bda0..0x18017be71` | `sss::device::WlanClient::WlanClient` | `WlanOpenHandle(dwClientVersion=2, pReserved=NULL, &dwNegVer, &hClient)` |
| `0x18017c310..0x18017c3ce` | `sss::device::WlanClient::~WlanClient` | `WlanCloseHandle(hClient, pReserved=NULL)` (guarded on `hClient != NULL`) |
| `0x18017b950..0x18017bd9d` | `sss::device::WifiManger::WifiManger` | Constructs `WlanClient`, calls `WlanRegisterNotification(hClient, dwNotifSource=0xFFFF [WLAN_NOTIFICATION_SOURCE_ALL], bIgnoreDuplicate=TRUE, func=0x180181210 [WlanNotificationAllCallback], pCallbackContext=NULL, pReserved=NULL, pdwPrevNotifSource=NULL)` |
| `0x18017c570..0x18017c6ea` | `sss::device::WifiManger::~WifiManger` | Unregisters with `WlanRegisterNotification(hClient, 0 [WLAN_NOTIFICATION_SOURCE_NONE], TRUE, NULL, NULL, NULL, NULL)` then calls `~WlanClient` |
| `0x18017f090..0x18017fa5a` | `sss::device::WifiManger::GetAllWlanInterfaces` | Calls `WlanEnumInterfaces(hClient, NULL, &pIfList)`. Iterates `0..pIfList->dwNumberOfItems-1` (stride `0x214`). Calls `ole32!StringFromGUID2(&pIfInfo->InterfaceGuid, buf, 0x28)` and `IPHLPAPI!GetAdaptersAddresses` (`0x18017fe20`, matching `"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}"`) to resolve IPv4 address. Checks `isState == 1` (`wlan_interface_state_connected`); if connected, calls helper `0x180182750` (`WlanQueryInterface`) to read current SSID. Also checks adapter description UTF-16 substrings `L"0E8D"`, `L"363E"`, `L"7961"` (MediaTek = type `1`) and `L"0BDA"`, `L"B812"` (Realtek = type `2`). Frees `pIfList` with `WlanFreeMemory`. |
| `0x180182750..0x180182946` | Query current SSID helper | Calls `WlanQueryInterface(hClient, pInterfaceGuid, OpCode=7 [wlan_intf_opcode_current_connection], NULL, &dwDataSize [init 0x25C], &pConnAttr, &opcodeValueType)`. Checks `pConnAttr != NULL && pConnAttr->isState == 1`, extracts `dot11Ssid` (`+0x208` length, `+0x20C` bytes), frees with `WlanFreeMemory`. |
| `0x180180710..0x180180f71` | `sss::device::WifiManger::ScanWiFi` | Enumerates interfaces, locates target netcard, creates a temporary `WlanClient` (`0x18017bda0`), registers `WlanRegisterNotification(hTemp, dwNotifSource=0x8 [WLAN_NOTIFICATION_SOURCE_ACM], TRUE, 0x180181930 [WlanNotificationCallback], NULL, NULL, NULL)`, calls `WlanScan(hTemp, &InterfaceGuid, NULL, NULL, NULL)`. If `WlanScan` returns `5` (`ERROR_ACCESS_DENIED`), maps to internal permission error `0x100030105`. Waits on future (`timeout=15s`, `0xf` at `0x180180b05`), unregisters notification (`dwNotifSource=0`), then calls `WlanGetAvailableNetworkList(hClient, &InterfaceGuid, dwFlags=0, NULL, &pBssList)`. Deduplicates non-empty SSIDs from `pBssList` (stride `0x274`, `+0x208`/`+0x20C`) and frees via `WlanFreeMemory`. |
| `0x18017dd80..0x18017e540` | `sss::device::WifiManger::ConnectWifiByInterface` | Checks if already connected to target SSID. Otherwise calls `0x18017e9f0` to build `WLANProfile` XML, calls `WlanSetProfile(hClient, &InterfaceGuid, dwFlags=0, profileXml, NULL, bOverwrite=TRUE, NULL, &dwReasonCode)`, logs `dwReasonCode` if non-zero. Registers `WlanRegisterNotification(hTemp, 0x8, TRUE, 0x180181930, ...)`, populates `WLAN_CONNECTION_PARAMETERS` (`wlanConnectionMode = 0 [wlan_connection_mode_profile]`, `strProfile = profileName`, `pDot11Ssid = NULL`, `pDesiredBssidList = NULL`, `dot11BssType = 3 [dot11_BSS_type_any]`, `dwFlags = 0`), calls `WlanConnect(hClient, &InterfaceGuid, &params, NULL)`, waits up to `35s` (`0x23` at `0x18017e28d`) for notification promise. |
| `0x18017e540..0x18017e9e7` | `sss::device::WifiManger::DisconnectWifiByInterface` | Opens temp handle, registers `WlanRegisterNotification(hTemp, 0x8, TRUE, 0x180181930, ...)`, calls `WlanDisconnect(hTemp, &InterfaceGuid, NULL)`, waits up to `15s` (`0xf` at `0x18017e7b5`) for `wlan_notification_acm_disconnected` (`0x15`), unregisters notification. |

### 2.2 `userinterface_b.dll` (`WirelessConnectFlowController.cpp`)

| Function Address Range | C++ Method / Role | `Wlan*` Calls & Exact Parameters |
|---|---|---|
| `0x180a83b50..0x180a849d7` | `GetCurrentConnectedWifiNetworks` | Calls `WlanOpenHandle(2, NULL, &dwNegVer, &hClient)` (checks `eax == 5` `ERROR_ACCESS_DENIED` -> Location permission prompt `ms-settings:privacy-location`), `WlanEnumInterfaces(hClient, NULL, &pIfList)`. For each interface, calls `WlanQueryInterface(hClient, &InterfaceGuid, OpCode=7 [wlan_intf_opcode_current_connection], NULL, &dwSize, &pConnAttr, &valType)` (also checks `eax == 5` for Location access denied!). If `isState == 1`, extracts `dot11Ssid` (`+0x208`/`+0x20C`). Frees `pConnAttr`, `pIfList`, closes handle. |
| `0x180a84e70..0x180a85148` | `GetWifiAdapterState` | Calls `WlanOpenHandle(2, ...)`, `WlanEnumInterfaces`, finds interface matching adapter description, maps `isState == 4` (`wlan_interface_state_disconnected`) -> `1`, `isState == 1` (`wlan_interface_state_connected`) -> `2`. Frees and closes. |
| `0x180a7d420..0x180a7dc2a` | `WirelessConnectFlowController` disconnect lambda | Calls `GetWifiAdapterState`; if connected (`== 2`), calls `WlanOpenHandle`, `WlanEnumInterfaces`, `WlanDisconnect(hClient, &InterfaceGuid, NULL)` on matching adapter, frees and closes, then polls `GetWifiAdapterState` until disconnected. |
| `0x180a96cc0..0x180a96eca` | Profile cleanup helper | Calls `WlanOpenHandle(2, ...)`, `WlanEnumInterfaces`, loops interfaces calling `WlanGetProfileList(hClient, &InterfaceGuid, NULL, &pProfileList)`. Loops profiles (stride `0x204`, `strProfileName` at `+0x8`), calls `WlanGetProfile(hClient, &InterfaceGuid, strProfileName, NULL, &pXml, &dwFlags, &dwGrantedAccess)`, parses XML via `QXmlStreamReader` (`0x180a95610`) to read `<SSID><name>`, frees `pXml`, checks prefix match (e.g. `BAMBU_` / `Bambu_PC_`), and calls `WlanDeleteProfile(hClient, &InterfaceGuid, strProfileName, NULL)` on match. |

---

## 3. Exact `WlanQueryInterface` Opcodes and Struct Layouts

### 3.1 `WlanQueryInterface` Opcodes Observed
- `wlan_intf_opcode_interface_state` = `6` (mapped via `WLAN_INTERFACE_STATE`, also reported in `WLAN_INTERFACE_INFO.isState`)
- `wlan_intf_opcode_current_connection` = `7` — directly passed in `r8d = 7` at `scan_device.dll+0x1827b8` and `userinterface_b.dll+0xa83e2e`
- `wlan_intf_opcode_channel_number` = `8` (returns `ULONG` channel number)

### 3.2 PE64 Struct Layouts Verified Against Disassembly Offsets

1. **`WLAN_INTERFACE_INFO_LIST` / `WLAN_INTERFACE_INFO`**
   - List header: `DWORD dwNumberOfItems` (`+0x00`), `DWORD dwIndex` (`+0x04`), `WLAN_INTERFACE_INFO InterfaceInfo[]` (`+0x08`).
   - Element stride: `0x214` (532 bytes; confirmed via `imul rsi, rax, 0x214` at `0x18017f194` and `0x180a83e02`):
     - `+0x000`: `GUID InterfaceGuid` (16 bytes; `+0x008` from list base)
     - `+0x010`: `WCHAR strInterfaceDescription[256]` (512 bytes; `+0x018` from list base)
     - `+0x210`: `WLAN_INTERFACE_STATE isState` (`DWORD`, 4 bytes; `+0x218` from list base; `1 = wlan_interface_state_connected`, `4 = wlan_interface_state_disconnected`)

2. **`WLAN_AVAILABLE_NETWORK_LIST` / `WLAN_AVAILABLE_NETWORK`**
   - List header: `DWORD dwNumberOfItems` (`+0x00`), `DWORD dwIndex` (`+0x04`), `WLAN_AVAILABLE_NETWORK Network[]` (`+0x08`).
   - Element stride: `0x274` (628 bytes; confirmed via `imul rdx, rax, 0x274` at `0x180180ce1`):
     - `+0x000`: `WCHAR strProfileName[256]` (512 bytes)
     - `+0x200`: `DOT11_SSID dot11Ssid` (`ULONG uSSIDLength` at `+0x200`, `UCHAR ucSSID[32]` at `+0x204`; confirmed `+0x208`/`+0x20C` from list base at `0x180180ce8`/`0x180180d06`)
     - `+0x224`: `DOT11_BSS_TYPE dot11BssType` (`DWORD`, `1 = infrastructure`, `2 = independent`, `3 = any`)
     - `+0x228`: `ULONG uNumberOfBssids`
     - `+0x22C`: `BOOL bNetworkConnectable`
     - `+0x230`: `WLAN_REASON_CODE wlanNotConnectableReason`
     - `+0x234`: `ULONG uNumberOfPhyTypes`
     - `+0x238`: `DOT11_PHY_TYPE dot11PhyTypes[8]` (32 bytes)
     - `+0x258`: `BOOL bMorePhyTypes`
     - `+0x25C`: `WLAN_SIGNAL_QUALITY wlanSignalQuality` (`ULONG`, `0..100`)
     - `+0x260`: `BOOL bSecurityEnabled`
     - `+0x264`: `DOT11_AUTH_ALGORITHM dot11DefaultAuthAlgorithm`
     - `+0x268`: `DOT11_CIPHER_ALGORITHM dot11DefaultCipherAlgorithm`
     - `+0x26C`: `DWORD dwFlags` (`1 = WLAN_AVAILABLE_NETWORK_CONNECTED`, `2 = WLAN_AVAILABLE_NETWORK_HAS_PROFILE`)
     - `+0x270`: `DWORD dwReserved`

3. **`WLAN_CONNECTION_ATTRIBUTES`** (total `0x25C` = 604 bytes; confirmed `0x25C` at `0x18018278f`):
   - `+0x000`: `WLAN_INTERFACE_STATE isState` (checked `== 1` at `0x180182815` and `0x180a84181`)
   - `+0x004`: `WLAN_CONNECTION_MODE wlanConnectionMode`
   - `+0x008`: `WCHAR strProfileName[256]` (512 bytes)
   - `+0x208`: `WLAN_ASSOCIATION_ATTRIBUTES wlanAssociationAttributes`:
     - `+0x208`: `DOT11_SSID dot11Ssid` (`uSSIDLength` at `+0x208`, `ucSSID[32]` at `+0x20C`; confirmed at `0x18018282f` and `0x180a8418a`)
     - `+0x22C`: `DOT11_BSS_TYPE dot11BssType`
     - `+0x230`: `DOT11_MAC_ADDRESS dot11Bssid` (6 bytes + 2 bytes pad)
     - `+0x238`: `DOT11_PHY_TYPE dot11PhyType`
     - `+0x23C`: `ULONG uDot11PhyIndex`
     - `+0x240`: `WLAN_SIGNAL_QUALITY wlanSignalQuality`
     - `+0x244`: `ULONG ulRxRate`
     - `+0x248`: `ULONG ulTxRate`
   - `+0x24C`: `WLAN_SECURITY_ATTRIBUTES wlanSecurityAttributes`:
     - `+0x24C`: `BOOL bSecurityEnabled`
     - `+0x250`: `BOOL bOneXEnabled`
     - `+0x254`: `DOT11_AUTH_ALGORITHM dot11AuthAlgorithm`
     - `+0x258`: `DOT11_CIPHER_ALGORITHM dot11CipherAlgorithm`

4. **`WLAN_PROFILE_INFO_LIST` / `WLAN_PROFILE_INFO`**
   - List header: `DWORD dwNumberOfItems` (`+0x00`), `DWORD dwIndex` (`+0x04`), `WLAN_PROFILE_INFO ProfileInfo[]` (`+0x08`).
   - Element stride: `0x204` (516 bytes; confirmed via `imul rsi, rax, 0x204` at `0x180a96d92`):
     - `+0x000`: `WCHAR strProfileName[256]` (512 bytes; `+0x008` from list base)
     - `+0x200`: `DWORD dwFlags` (4 bytes)

5. **`WLAN_NOTIFICATION_DATA`** (40 bytes on PE64):
   - `+0x00`: `DWORD NotificationSource` (`0x8 = WLAN_NOTIFICATION_SOURCE_ACM`, `0x10 = WLAN_NOTIFICATION_SOURCE_MSM`, `0xFFFF = WLAN_NOTIFICATION_SOURCE_ALL`)
   - `+0x04`: `DWORD NotificationCode`
   - `+0x08`: `GUID InterfaceGuid` (16 bytes)
   - `+0x18`: `DWORD dwDataSize` (+ 4 bytes pad)
   - `+0x20`: `PVOID pData` (confirmed `mov rbx, qword ptr [rdi + 0x20]` at `0x1801812c2`)

---

## 4. `WLANProfile` XML Template and Scanner AP Prefixes

Disassembly of `0x18017e9f0` in `scan_device.dll` reconstructs the exact XML template generated by `WifiManger::ConnectWifiByInterface`:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<WLANProfile xmlns="http://www.microsoft.com/networking/WLAN/profile/v1">
  <name>{SSID}</name>
  <SSIDConfig>
    <SSID>
      <hex>{HEX_SSID}</hex>
      <name>{SSID}</name>
    </SSID>
  </SSIDConfig>
  <connectionType>ESS</connectionType>
  <connectionMode>manual</connectionMode>
  <autoSwitch>false</autoSwitch>
  <MSM>
    <security>
      <authEncryption>
        <authentication>WPA2PSK</authentication>
        <encryption>AES</encryption>
        <useOneX>false</useOneX>
      </authEncryption>
      <sharedKey>
        <keyType>passPhrase</keyType>
        <protected>false</protected>
        <keyMaterial>{PASSWORD}</keyMaterial>
      </sharedKey>
    </security>
  </MSM>
</WLANProfile>
```

Scanner AP / profile markers observed in `.rdata` / `.text`:
- `BAMBU_` (ASCII in `scan_device.dll` at `0x3b89xx`, UTF-16LE in `userinterface_b.dll` at `0x1121d90+`)
- `Bambu_PC_` (UTF-16LE in `userinterface_b.dll`, local hotspot / PC identifier prefix)
- Note: `S1*` / `3Devok*` AP SSID prefixes are not hardcoded in `scan_device.dll` or `userinterface_b.dll` (the 3Devok code lives in `E:\GitlabRunner\builds\...\3devok_desktop\src\userinterface_b\src\WirelessConnectFlowController.cpp` and passes `BAMBU_` / dynamic scanner SSIDs via `scan_config.db` / device discovery).

---

## 5. Notification Callbacks and Reason Codes

Two callbacks are registered in `scan_device.dll`:

1. **`WlanNotificationAllCallback` (`0x180181210`)**, registered with `dwNotifSource = 0xFFFF` (`WLAN_NOTIFICATION_SOURCE_ALL`):
   - `NotificationSource == 0x8` (`WLAN_NOTIFICATION_SOURCE_ACM`):
     - `0x0A` (`10`, `wlan_notification_acm_connection_complete`): reads `WLAN_CONNECTION_NOTIFICATION_DATA` (`dot11Ssid` at `+0x204`/`+0x208`, `wlanReasonCode` at `+0x230`).
     - `0x15` (`21`, `wlan_notification_acm_disconnected`): reads same offsets.
   - `NotificationSource == 0x10` (`WLAN_NOTIFICATION_SOURCE_MSM`):
     - `0x0A` (`10`, `wlan_notification_msm_disconnected`): reads `WLAN_MSM_NOTIFICATION_DATA` (`dot11Ssid` at `+0x204`/`+0x208`, `wlanReasonCode` at `+0x240`). Checks `wlanReasonCode == 0x38001` (`WLAN_REASON_CODE_USER_CANCELLED` / user-initiated disconnect) to set `disconnect_by_user`.

2. **`WlanNotificationCallback` (`0x180181930`)**, registered with `dwNotifSource = 0x8` (`WLAN_NOTIFICATION_SOURCE_ACM`) around `WlanScan`, `WlanConnect`, and `WlanDisconnect`:
   - `0x07` (`7`, `wlan_notification_acm_scan_complete`): resolves scan future (wait timeout 15 s).
   - `0x0A` (`10`, `wlan_notification_acm_connection_complete`): resolves connect future with `0` (success).
   - `0x0B` (`11`, `wlan_notification_acm_connection_attempt_fail`): reads `wlanReasonCode` at `+0x230`:
     - `0x48014` (294932) -> password mismatch (`[wifi] wifi password missmatch`)
     - `0x38014` -> internal error code `0x100030102`
     - `0x38002` -> internal error code `0x100030103`
   - `0x15` (`21`, `wlan_notification_acm_disconnected`): resolves disconnect future with `1` (wait timeout 15 s).
