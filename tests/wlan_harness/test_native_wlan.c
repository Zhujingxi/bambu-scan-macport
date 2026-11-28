#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bambuscan_protocol.h"
#include "bs_wlan.h"

int main(void) {
    char tmpdir[] = "/tmp/bs_wlan_profiles_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    setenv("BAMBUSCAN_WLAN_PROFILES_DIR", tmpdir, 1);

    uint32_t status = 999;
    void *resp = NULL;
    uint32_t resp_len = 0;

    /* 1. Enum interfaces */
    assert(bs_wlan_handle_request(BS_CMD_WLAN_ENUM_INTERFACES, NULL, 0, &status, &resp, &resp_len) == 0);
    assert(status == BS_OK);
    assert(resp != NULL && resp_len == sizeof(BsWlanEnumResp));
    BsWlanEnumResp *eresp = (BsWlanEnumResp *)resp;
    printf("[native] interfaces count=%u\n", eresp->count);
    assert(eresp->count >= 1);
    BsWlanInterfaceWire iface0 = eresp->ifaces[0];
    printf("[native] iface[0]: bsd=%s state=%u ch=%u sig=%u phy=%u tx=%u ssid=%s "
           "hw_mac=%02x:%02x:%02x:%02x:%02x:%02x(valid=%u) loc_auth=%u\n",
           iface0.bsd_name, iface0.state, iface0.channel, iface0.signal_quality,
           iface0.phy_type, iface0.tx_rate_kbps, iface0.current_ssid,
           iface0.hw_mac[0], iface0.hw_mac[1], iface0.hw_mac[2],
           iface0.hw_mac[3], iface0.hw_mac[4], iface0.hw_mac[5],
           iface0.hw_mac_valid, iface0.location_authorized);
    assert(strncmp(iface0.bsd_name, "en", 2) == 0 && iface0.bsd_name[2] != '\0');
    bs_wlan_free(resp);

    /* 2. Query interface */
    assert(bs_wlan_handle_request(BS_CMD_WLAN_QUERY_INTERFACE, iface0.guid, 16, &status, &resp, &resp_len) == 0);
    assert(status == BS_OK && resp_len == sizeof(BsWlanInterfaceWire));
    BsWlanInterfaceWire *qwire = (BsWlanInterfaceWire *)resp;
    assert(memcmp(qwire->guid, iface0.guid, 16) == 0);
    bs_wlan_free(resp);

    /* 3. Scan & get networks */
    BsWlanScanReq sreq;
    memset(&sreq, 0, sizeof(sreq));
    memcpy(sreq.guid, iface0.guid, 16);
    assert(bs_wlan_handle_request(BS_CMD_WLAN_SCAN, &sreq, sizeof(sreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK);
    bs_wlan_free(resp);

    assert(bs_wlan_handle_request(BS_CMD_WLAN_GET_NETWORKS, &sreq, sizeof(sreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK && resp_len == sizeof(BsWlanNetworksResp));
    BsWlanNetworksResp *nresp = (BsWlanNetworksResp *)resp;
    printf("[native] networks count=%u\n", nresp->count);
    for (uint32_t i = 0; i < nresp->count && i < 3; ++i) {
        printf("  net[%u]: ssid='%s' len=%u rssi=%d sig=%u ch=%u auth=%u cipher=%u\n",
               i, nresp->networks[i].ssid, nresp->networks[i].ssid_len,
               nresp->networks[i].rssi_dbm, nresp->networks[i].signal_quality,
               nresp->networks[i].channel, nresp->networks[i].auth_algo,
               nresp->networks[i].cipher_algo);
    }
    bs_wlan_free(resp);

    /* 4. Profile round-trip */
    const char *xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n"
        "  <name>BAMBU_TEST_AP</name>\n"
        "  <SSIDConfig><SSID><hex>42414D42555F544553545F4150</hex><name>BAMBU_TEST_AP</name></SSID></SSIDConfig>\n"
        "  <connectionType>ESS</connectionType>\n"
        "  <connectionMode>manual</connectionMode>\n"
        "  <MSM><security><authEncryption><authentication>WPA2PSK</authentication>"
        "  <encryption>AES</encryption><useOneX>false</useOneX></authEncryption>"
        "  <sharedKey><keyType>passPhrase</keyType><protected>false</protected>"
        "  <keyMaterial>12345678</keyMaterial></sharedKey></security></MSM>\n"
        "</WLANProfile>";
    uint32_t xml_len = (uint32_t)strlen(xml) + 1;
    uint32_t set_len = (uint32_t)sizeof(BsWlanProfileReq) + xml_len;
    uint8_t *set_buf = (uint8_t *)calloc(1, set_len);
    BsWlanProfileReq *preq = (BsWlanProfileReq *)set_buf;
    memcpy(preq->guid, iface0.guid, 16);
    preq->xml_len = xml_len;
    preq->flags = 1; /* bOverwrite = 1 */
    memcpy(set_buf + sizeof(BsWlanProfileReq), xml, xml_len);
    assert(bs_wlan_handle_request(BS_CMD_WLAN_SET_PROFILE, set_buf, set_len, &status, &resp, &resp_len) == 0);
    assert(status == BS_OK);
    free(set_buf);
    bs_wlan_free(resp);

    /* Check profile list */
    BsWlanProfileReq lreq;
    memset(&lreq, 0, sizeof(lreq));
    memcpy(lreq.guid, iface0.guid, 16);
    assert(bs_wlan_handle_request(BS_CMD_WLAN_GET_PROFILE_LIST, &lreq, sizeof(lreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK && resp_len == sizeof(BsWlanProfileListResp));
    BsWlanProfileListResp *lresp = (BsWlanProfileListResp *)resp;
    assert(lresp->count == 1 && strcmp(lresp->profiles[0].profile_name, "BAMBU_TEST_AP") == 0);
    bs_wlan_free(resp);

    /* Check GetProfile */
    snprintf(lreq.profile_name, sizeof(lreq.profile_name), "BAMBU_TEST_AP");
    assert(bs_wlan_handle_request(BS_CMD_WLAN_GET_PROFILE, &lreq, sizeof(lreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK && resp_len > sizeof(BsWlanProfileDataResp));
    BsWlanProfileDataResp *gd = (BsWlanProfileDataResp *)resp;
    assert(strstr((const char *)resp + sizeof(BsWlanProfileDataResp), "<keyMaterial>12345678</keyMaterial>") != NULL);
    (void)gd;
    bs_wlan_free(resp);

    /* Check Connect to bogus SSID returns clean NOT_FOUND without touching live Wi-Fi */
    BsWlanConnectReq creq;
    memset(&creq, 0, sizeof(creq));
    memcpy(creq.guid, iface0.guid, 16);
    snprintf(creq.ssid, sizeof(creq.ssid), "__BambuScan_NonExistent_Test_SSID__");
    creq.ssid_len = (uint32_t)strlen(creq.ssid);
    assert(bs_wlan_handle_request(BS_CMD_WLAN_CONNECT, &creq, sizeof(creq), &status, &resp, &resp_len) == 0);
    assert(status == BS_ERR_NOT_FOUND);
    BsWlanOpResp *op = (BsWlanOpResp *)resp;
    assert(op->win32_error == 1168u);
    printf("[native] bogus connect cleanly returned status=%u win32=%u\n", status, op->win32_error);
    bs_wlan_free(resp);

    /* Delete profile */
    assert(bs_wlan_handle_request(BS_CMD_WLAN_DELETE_PROFILE, &lreq, sizeof(lreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK);
    bs_wlan_free(resp);

    /* Verify empty */
    assert(bs_wlan_handle_request(BS_CMD_WLAN_GET_PROFILE_LIST, &lreq, sizeof(lreq), &status, &resp, &resp_len) == 0);
    assert(status == BS_OK);
    lresp = (BsWlanProfileListResp *)resp;
    assert(lresp->count == 0);
    bs_wlan_free(resp);

    rmdir(tmpdir);
    printf("[native] ALL NATIVE COREWLAN TESTS PASSED\n");
    return 0;
}
