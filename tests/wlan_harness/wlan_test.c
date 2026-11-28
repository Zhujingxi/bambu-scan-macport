#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <iphlpapi.h>
#include <windows.h>
#include <wlanapi.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int ascii_stricmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        ++a;
        ++b;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
        return 1; \
    } \
} while (0)

typedef struct TestNotifCtx {
    HANDLE scan_event;
    HANDLE disc_event;
    GUID   expected_guid;
    volatile LONG scan_complete_seen;
    volatile LONG disc_seen;
    DWORD  disc_reason;
} TestNotifCtx;

static void WINAPI test_notif_callback(PWLAN_NOTIFICATION_DATA pData, PVOID pContext) {
    TestNotifCtx *ctx = (TestNotifCtx *)pContext;
    if (!pData || !ctx) return;

    if (pData->NotificationSource == WLAN_NOTIFICATION_SOURCE_ACM &&
        pData->NotificationCode == wlan_notification_acm_scan_complete) {
        if (memcmp(&pData->InterfaceGuid, &ctx->expected_guid, sizeof(GUID)) == 0) {
            InterlockedIncrement(&ctx->scan_complete_seen);
            SetEvent(ctx->scan_event);
        }
    } else if (pData->NotificationSource == WLAN_NOTIFICATION_SOURCE_ACM &&
               pData->NotificationCode == wlan_notification_acm_disconnected) {
        if (pData->pData && pData->dwDataSize >= sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
            const WLAN_CONNECTION_NOTIFICATION_DATA *cnd =
                (const WLAN_CONNECTION_NOTIFICATION_DATA *)pData->pData;
            ctx->disc_reason = cnd->wlanReasonCode;
        }
        InterlockedIncrement(&ctx->disc_seen);
        SetEvent(ctx->disc_event);
    }
}

static void print_guid(const GUID *g) {
    printf("{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
           (unsigned long)g->Data1, (unsigned int)g->Data2, (unsigned int)g->Data3,
           g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
           g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

int main(void) {
    printf("=== BambuScan Wine wlanapi.dll Test Harness ===\n");
    fflush(stdout);

    /* 1. WlanOpenHandle */
    DWORD neg_ver = 0;
    HANDLE hClient = NULL;
    DWORD rc = WlanOpenHandle(2, NULL, &neg_ver, &hClient);
    printf("[1] WlanOpenHandle -> rc=%lu neg_ver=%lu handle=%p\n",
           (unsigned long)rc, (unsigned long)neg_ver, hClient);
    CHECK(rc == ERROR_SUCCESS, "WlanOpenHandle failed");
    CHECK(neg_ver == 2, "Negotiated version != 2");
    CHECK(hClient != NULL, "Client handle is NULL");

    /* Verify bogus handle handling */
    PWLAN_INTERFACE_INFO_LIST bogus_list = NULL;
    DWORD bogus_rc = WlanEnumInterfaces((HANDLE)(ULONG_PTR)0x1234, NULL, &bogus_list);
    CHECK(bogus_rc == ERROR_INVALID_HANDLE, "Bogus handle should return ERROR_INVALID_HANDLE");

    /* 2. WlanEnumInterfaces */
    PWLAN_INTERFACE_INFO_LIST pIfList = NULL;
    rc = WlanEnumInterfaces(hClient, NULL, &pIfList);
    printf("[2] WlanEnumInterfaces -> rc=%lu count=%lu\n",
           (unsigned long)rc, pIfList ? (unsigned long)pIfList->dwNumberOfItems : 0ul);
    CHECK(rc == ERROR_SUCCESS, "WlanEnumInterfaces failed");
    CHECK(pIfList != NULL && pIfList->dwNumberOfItems >= 1, "No Wi-Fi interfaces enumerated");
    /* A list buffer sized too small corrupts the next heap block silently; catch it here. */
    CHECK(HeapValidate(GetProcessHeap(), 0, NULL), "Process heap corrupted after WlanEnumInterfaces");

    char desc_utf8[512];
    memset(desc_utf8, 0, sizeof(desc_utf8));
    WideCharToMultiByte(CP_UTF8, 0, pIfList->InterfaceInfo[0].strInterfaceDescription,
                        -1, desc_utf8, sizeof(desc_utf8), NULL, NULL);
    printf("    iface[0]: desc=\"%s\" state=%d guid=", desc_utf8,
           (int)pIfList->InterfaceInfo[0].isState);
    print_guid(&pIfList->InterfaceInfo[0].InterfaceGuid);
    printf("\n");
    CHECK(strstr(desc_utf8, "(en") != NULL, "Expected macOS en* adapter in interface description");

    GUID ifGuid = pIfList->InterfaceInfo[0].InterfaceGuid;

    /* [2b] Verify InterfaceGuid matches GetAdaptersAddresses AdapterName */
    char guid_str[64];
    snprintf(guid_str, sizeof(guid_str),
             "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             (unsigned long)ifGuid.Data1, (unsigned int)ifGuid.Data2, (unsigned int)ifGuid.Data3,
             ifGuid.Data4[0], ifGuid.Data4[1], ifGuid.Data4[2], ifGuid.Data4[3],
             ifGuid.Data4[4], ifGuid.Data4[5], ifGuid.Data4[6], ifGuid.Data4[7]);

    ULONG gaa_len = 16384;
    PIP_ADAPTER_ADDRESSES pAddrs = NULL;
    ULONG gaa_rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 4; ++attempt) {
        pAddrs = (PIP_ADAPTER_ADDRESSES)HeapAlloc(GetProcessHeap(), 0, gaa_len);
        CHECK(pAddrs != NULL, "HeapAlloc for GetAdaptersAddresses failed");
        gaa_rc = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX, NULL, pAddrs, &gaa_len);
        if (gaa_rc != ERROR_BUFFER_OVERFLOW) break;
        HeapFree(GetProcessHeap(), 0, pAddrs);
        pAddrs = NULL;
    }
    if (gaa_rc != NO_ERROR || pAddrs == NULL) {
        if (pAddrs) HeapFree(GetProcessHeap(), 0, pAddrs);
        CHECK(0, "GetAdaptersAddresses failed");
    }

    BOOL guid_matched = FALSE;
    char ipv4_buf[64] = "(none)";
    for (PIP_ADAPTER_ADDRESSES aa = pAddrs; aa != NULL; aa = aa->Next) {
        if (aa->AdapterName && ascii_stricmp(aa->AdapterName, guid_str) == 0) {
            guid_matched = TRUE;
            for (PIP_ADAPTER_UNICAST_ADDRESS ua = aa->FirstUnicastAddress;
                 ua != NULL; ua = ua->Next) {
                if (ua->Address.lpSockaddr &&
                    ua->Address.lpSockaddr->sa_family == AF_INET) {
                    const struct sockaddr_in *sin =
                        (const struct sockaddr_in *)ua->Address.lpSockaddr;
                    const unsigned char *b = (const unsigned char *)&sin->sin_addr;
                    snprintf(ipv4_buf, sizeof(ipv4_buf), "%u.%u.%u.%u",
                             b[0], b[1], b[2], b[3]);
                    break;
                }
            }
            break;
        }
    }
    HeapFree(GetProcessHeap(), 0, pAddrs);
    printf("[2b] GetAdaptersAddresses match for %s -> matched=%d ipv4=%s\n",
           guid_str, (int)guid_matched, ipv4_buf);
    CHECK(guid_matched, "InterfaceGuid did not match any GetAdaptersAddresses AdapterName");

    /* 3. WlanQueryInterface */
    DWORD data_sz = 0;
    PVOID pData = NULL;
    WLAN_OPCODE_VALUE_TYPE val_type = wlan_opcode_value_type_query_only;
    rc = WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_interface_state,
                            NULL, &data_sz, &pData, &val_type);
    CHECK(rc == ERROR_SUCCESS && pData && data_sz == sizeof(WLAN_INTERFACE_STATE),
          "WlanQueryInterface(interface_state) failed");
    WLAN_INTERFACE_STATE ifState = *(WLAN_INTERFACE_STATE *)pData;
    printf("[3a] WlanQueryInterface(interface_state=6) -> state=%d size=%lu\n",
           (int)ifState, (unsigned long)data_sz);
    WlanFreeMemory(pData);
    pData = NULL;

    rc = WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_channel_number,
                            NULL, &data_sz, &pData, NULL);
    CHECK(rc == ERROR_SUCCESS && pData && data_sz == sizeof(ULONG),
          "WlanQueryInterface(channel_number) failed");
    ULONG channel = *(ULONG *)pData;
    printf("[3b] WlanQueryInterface(channel_number=8) -> ch=%lu size=%lu\n",
           (unsigned long)channel, (unsigned long)data_sz);
    WlanFreeMemory(pData);
    pData = NULL;

    if (ifState == wlan_interface_state_connected) {
        CHECK(channel > 0, "Connected interface must have non-zero channel");
        rc = WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_current_connection,
                                NULL, &data_sz, &pData, NULL);
        CHECK(rc == ERROR_SUCCESS && pData && data_sz == sizeof(WLAN_CONNECTION_ATTRIBUTES),
              "WlanQueryInterface(current_connection) failed");
        PWLAN_CONNECTION_ATTRIBUTES conn = (PWLAN_CONNECTION_ATTRIBUTES)pData;
        char cur_ssid[64];
        memset(cur_ssid, 0, sizeof(cur_ssid));
        DWORD slen = conn->wlanAssociationAttributes.dot11Ssid.uSSIDLength;
        if (slen > 32) slen = 32;
        memcpy(cur_ssid, conn->wlanAssociationAttributes.dot11Ssid.ucSSID, slen);
        printf("[3c] WlanQueryInterface(current_connection=7) -> ssid=\"%s\" sig=%lu tx=%lu phy=%d sec=%d\n",
               cur_ssid,
               (unsigned long)conn->wlanAssociationAttributes.wlanSignalQuality,
               (unsigned long)conn->wlanAssociationAttributes.ulTxRate,
               (int)conn->wlanAssociationAttributes.dot11PhyType,
               (int)conn->wlanSecurityAttributes.bSecurityEnabled);
        CHECK(slen > 0, "current_connection SSID length == 0");
        WlanFreeMemory(pData);
        pData = NULL;
    }

    /* 4. WlanRegisterNotification + WlanScan */
    TestNotifCtx nctx;
    memset(&nctx, 0, sizeof(nctx));
    nctx.scan_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    nctx.disc_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    nctx.expected_guid = ifGuid;
    CHECK(nctx.scan_event != NULL && nctx.disc_event != NULL, "CreateEventW failed");

    DWORD prev_src = 0;
    rc = WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_ACM, TRUE,
                                  test_notif_callback, &nctx, NULL, &prev_src);
    printf("[4a] WlanRegisterNotification -> rc=%lu prev=%lu\n",
           (unsigned long)rc, (unsigned long)prev_src);
    CHECK(rc == ERROR_SUCCESS, "WlanRegisterNotification failed");

    rc = WlanScan(hClient, &ifGuid, NULL, NULL, NULL);
    printf("[4b] WlanScan -> rc=%lu\n", (unsigned long)rc);
    CHECK(rc == ERROR_SUCCESS, "WlanScan failed");

    DWORD wrc = WaitForSingleObject(nctx.scan_event, 10000);
    printf("[4c] Scan notification wait -> wait=%lu seen=%ld\n",
           (unsigned long)wrc, (long)nctx.scan_complete_seen);
    CHECK(wrc == WAIT_OBJECT_0 && nctx.scan_complete_seen >= 1,
          "Did not receive wlan_notification_acm_scan_complete callback");

    /* 5. WlanGetAvailableNetworkList */
    PWLAN_AVAILABLE_NETWORK_LIST pNetList = NULL;
    rc = WlanGetAvailableNetworkList(hClient, &ifGuid,
                                     WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES,
                                     NULL, &pNetList);
    printf("[5] WlanGetAvailableNetworkList -> rc=%lu count=%lu\n",
           (unsigned long)rc, pNetList ? (unsigned long)pNetList->dwNumberOfItems : 0ul);
    CHECK(rc == ERROR_SUCCESS && pNetList != NULL, "WlanGetAvailableNetworkList failed");
    CHECK(pNetList->dwNumberOfItems > 0, "Expected at least 1 scanned Wi-Fi network");
    for (DWORD i = 0; i < pNetList->dwNumberOfItems; ++i) {
        const WLAN_AVAILABLE_NETWORK *net = &pNetList->Network[i];
        CHECK(net->dot11Ssid.uSSIDLength > 0 && net->dot11Ssid.uSSIDLength <= 32,
              "Invalid SSID length in network entry");
        if (i < 5) {
            char nssid[64];
            memset(nssid, 0, sizeof(nssid));
            memcpy(nssid, net->dot11Ssid.ucSSID, net->dot11Ssid.uSSIDLength);
            printf("    net[%lu]: ssid=\"%s\" sig=%lu sec=%d auth=%u cipher=%u flags=0x%lx\n",
                   (unsigned long)i, nssid, (unsigned long)net->wlanSignalQuality,
                   (int)net->bSecurityEnabled, (unsigned)net->dot11DefaultAuthAlgorithm,
                   (unsigned)net->dot11DefaultCipherAlgorithm, (unsigned long)net->dwFlags);
        }
    }
    WlanFreeMemory(pNetList);

    /* 6. WlanSetProfile -> WlanGetProfileList -> WlanGetProfile -> WlanDeleteProfile */
    static const WCHAR *kProfName = L"__BambuScan_WineTest_Profile__";
    static const WCHAR *kProfXml =
        L"<?xml version=\"1.0\"?>\r\n"
        L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\r\n"
        L"  <name>__BambuScan_WineTest_Profile__</name>\r\n"
        L"  <SSIDConfig><SSID><name>BAMBU_WINE_TEST_SSID</name></SSID></SSIDConfig>\r\n"
        L"  <connectionType>ESS</connectionType>\r\n"
        L"  <connectionMode>manual</connectionMode>\r\n"
        L"  <MSM><security><authEncryption>"
        L"<authentication>WPA2PSK</authentication>"
        L"<encryption>AES</encryption>"
        L"<useOneX>false</useOneX>"
        L"</authEncryption><sharedKey>"
        L"<keyType>passPhrase</keyType>"
        L"<protected>false</protected>"
        L"<keyMaterial>testpass1234</keyMaterial>"
        L"</sharedKey></security></MSM>\r\n"
        L"</WLANProfile>";

    DWORD reason = 0;
    rc = WlanSetProfile(hClient, &ifGuid, 0, kProfXml, NULL, TRUE, NULL, &reason);
    printf("[6a] WlanSetProfile -> rc=%lu reason=0x%lx\n",
           (unsigned long)rc, (unsigned long)reason);
    CHECK(rc == ERROR_SUCCESS, "WlanSetProfile failed");

    rc = WlanSetProfile(hClient, &ifGuid, 0, kProfXml, NULL, FALSE, NULL, &reason);
    CHECK(rc == ERROR_ALREADY_EXISTS, "WlanSetProfile overwrite=FALSE should fail with ERROR_ALREADY_EXISTS");

    PWLAN_PROFILE_INFO_LIST pProfList = NULL;
    rc = WlanGetProfileList(hClient, &ifGuid, NULL, &pProfList);
    CHECK(rc == ERROR_SUCCESS && pProfList != NULL, "WlanGetProfileList failed");
    BOOL found_prof = FALSE;
    for (DWORD i = 0; i < pProfList->dwNumberOfItems; ++i) {
        if (wcscmp(pProfList->ProfileInfo[i].strProfileName, kProfName) == 0) {
            found_prof = TRUE;
            break;
        }
    }
    printf("[6b] WlanGetProfileList -> count=%lu found_test_profile=%d\n",
           (unsigned long)pProfList->dwNumberOfItems, (int)found_prof);
    CHECK(found_prof, "Stored profile missing from WlanGetProfileList");
    WlanFreeMemory(pProfList);

    LPWSTR pXmlOut = NULL;
    DWORD flagsOut = WLAN_PROFILE_GET_PLAINTEXT_KEY;
    DWORD accessOut = 0;
    rc = WlanGetProfile(hClient, &ifGuid, kProfName, NULL, &pXmlOut, &flagsOut, &accessOut);
    CHECK(rc == ERROR_SUCCESS && pXmlOut != NULL, "WlanGetProfile failed");
    CHECK(wcsstr(pXmlOut, L"<keyMaterial>testpass1234</keyMaterial>") != NULL,
          "WlanGetProfile XML missing expected keyMaterial");
    printf("[6c] WlanGetProfile -> rc=%lu flags=0x%lx access=0x%lx xml_len=%zu\n",
           (unsigned long)rc, (unsigned long)flagsOut, (unsigned long)accessOut,
           wcslen(pXmlOut));
    WlanFreeMemory(pXmlOut);

    /* 7. Negative WlanConnect test (never disrupt live host Wi-Fi) */
    DOT11_SSID bogus_ssid;
    memset(&bogus_ssid, 0, sizeof(bogus_ssid));
    const char *bogus_name = "__BambuScan_NonExistent_Test_SSID__";
    bogus_ssid.uSSIDLength = 32;
    memcpy(bogus_ssid.ucSSID, bogus_name, 32);
    WLAN_CONNECTION_PARAMETERS cp;
    memset(&cp, 0, sizeof(cp));
    cp.wlanConnectionMode = wlan_connection_mode_profile;
    cp.strProfile = kProfName;
    cp.pDot11Ssid = &bogus_ssid;
    cp.dot11BssType = dot11_BSS_type_infrastructure;
    rc = WlanConnect(hClient, &ifGuid, &cp, NULL);
    printf("[7] WlanConnect(bogus SSID) -> rc=%lu (expected ERROR_NOT_FOUND=1168)\n",
           (unsigned long)rc);
    CHECK(rc == ERROR_NOT_FOUND || rc == ERROR_INVALID_PROFILE,
          "Bogus WlanConnect did not return expected error");

    /* Optional dry-run disconnect callback test */
    const char *dry_env = getenv("BAMBUSCAN_WLAN_DRY_RUN");
    if (dry_env && strcmp(dry_env, "1") == 0) {
        rc = WlanDisconnect(hClient, &ifGuid, NULL);
        CHECK(rc == ERROR_SUCCESS, "Dry-run WlanDisconnect failed");
        DWORD dw = WaitForSingleObject(nctx.disc_event, 5000);
        printf("[7b] Dry-run WlanDisconnect -> wait=%lu reason=0x%lx\n",
               (unsigned long)dw, (unsigned long)nctx.disc_reason);
        CHECK(dw == WAIT_OBJECT_0 && nctx.disc_seen >= 1 && nctx.disc_reason == 0x38001u,
              "Dry-run disconnect notification missing or wrong reason");
    }

    /* Delete test profile and confirm cleanup */
    rc = WlanDeleteProfile(hClient, &ifGuid, kProfName, NULL);
    CHECK(rc == ERROR_SUCCESS, "WlanDeleteProfile failed");
    pProfList = NULL;
    rc = WlanGetProfileList(hClient, &ifGuid, NULL, &pProfList);
    CHECK(rc == ERROR_SUCCESS && pProfList != NULL, "Post-delete WlanGetProfileList failed");
    found_prof = FALSE;
    for (DWORD i = 0; i < pProfList->dwNumberOfItems; ++i) {
        if (wcscmp(pProfList->ProfileInfo[i].strProfileName, kProfName) == 0) {
            found_prof = TRUE;
        }
    }
    CHECK(!found_prof, "Profile still present after WlanDeleteProfile");
    printf("[6d] WlanDeleteProfile -> verified removed\n");
    WlanFreeMemory(pProfList);

    /* 8. Cleanup */
    rc = WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_NONE, FALSE,
                                  NULL, NULL, NULL, NULL);
    CHECK(rc == ERROR_SUCCESS, "WlanRegisterNotification(NONE) failed");
    WlanFreeMemory(pIfList);
    CloseHandle(nctx.scan_event);
    CloseHandle(nctx.disc_event);
    CHECK(HeapValidate(GetProcessHeap(), 0, NULL), "Process heap corrupted by Wlan* list results");

    rc = WlanCloseHandle(hClient, NULL);
    printf("[8] WlanCloseHandle -> rc=%lu\n", (unsigned long)rc);
    CHECK(rc == ERROR_SUCCESS, "WlanCloseHandle failed");

    printf("ALL WINE WLANAPI TESTS PASSED\n");
    return 0;
}
