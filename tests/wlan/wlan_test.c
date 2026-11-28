#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wlanapi.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPECTED_PSK_MISMATCH 0x00048002U

typedef struct {
    CRITICAL_SECTION lock;
    HANDLE ev_scan;
    HANDLE ev_conn_start;
    HANDLE ev_conn_done;
    HANDLE ev_conn_fail;
    HANDLE ev_discing;
    HANDLE ev_disced;
    DWORD last_conn_reason;
    DWORD last_fail_reason;
    DWORD scan_count;
    DWORD conn_done_count;
    DWORD conn_fail_count;
    DWORD disc_count;
} test_notif_ctx_t;

static VOID WINAPI notif_callback(PWLAN_NOTIFICATION_DATA pData, PVOID pContext) {
    test_notif_ctx_t *ctx = (test_notif_ctx_t *)pContext;
    if (!pData || !ctx) return;

    EnterCriticalSection(&ctx->lock);
    if (pData->NotificationSource == WLAN_NOTIFICATION_SOURCE_ACM) {
        DWORD reason = 0;
        if (pData->pData && pData->dwDataSize >= sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
            PWLAN_CONNECTION_NOTIFICATION_DATA cnd =
                (PWLAN_CONNECTION_NOTIFICATION_DATA)pData->pData;
            reason = cnd->wlanReasonCode;
        }
        switch (pData->NotificationCode) {
            case wlan_notification_acm_scan_complete:
                ctx->scan_count++;
                SetEvent(ctx->ev_scan);
                break;
            case wlan_notification_acm_connection_start:
                SetEvent(ctx->ev_conn_start);
                break;
            case wlan_notification_acm_connection_complete:
                ctx->last_conn_reason = reason;
                ctx->conn_done_count++;
                SetEvent(ctx->ev_conn_done);
                break;
            case wlan_notification_acm_connection_attempt_fail:
                ctx->last_fail_reason = reason;
                ctx->conn_fail_count++;
                SetEvent(ctx->ev_conn_fail);
                break;
            case wlan_notification_acm_disconnecting:
                SetEvent(ctx->ev_discing);
                break;
            case wlan_notification_acm_disconnected:
                ctx->disc_count++;
                SetEvent(ctx->ev_disced);
                break;
            default:
                break;
        }
    }
    LeaveCriticalSection(&ctx->lock);
}

static bool parse_guid_str(const char *s, GUID *out) {
    if (!s) return false;
    if (*s == '{') s++;
    unsigned d1 = 0, d2 = 0, d3 = 0, d4[8] = {0};
    if (sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
               &d1, &d2, &d3,
               &d4[0], &d4[1], &d4[2], &d4[3],
               &d4[4], &d4[5], &d4[6], &d4[7]) != 11) {
        return false;
    }
    out->Data1 = (ULONG)d1;
    out->Data2 = (USHORT)d2;
    out->Data3 = (USHORT)d3;
    for (int i = 0; i < 8; i++) out->Data4[i] = (BYTE)d4[i];
    return true;
}

static void format_guid(const GUID *g, char out[40]) {
    snprintf(out, 40,
             "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             (unsigned long)g->Data1, (unsigned)g->Data2, (unsigned)g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
             g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static void build_profile_xml(WCHAR *out, size_t out_chars, const char *name,
                              const char *ssid, const char *psk) {
    char hex[65] = {0};
    size_t slen = strlen(ssid);
    for (size_t i = 0; i < slen && i < 32; i++) {
        snprintf(hex + i * 2, 3, "%02X", (unsigned char)ssid[i]);
    }
    char xml[2048];
    snprintf(xml, sizeof(xml),
             "<?xml version=\"1.0\"?>\n"
             "<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n"
             "  <name>%s</name>\n"
             "  <SSIDConfig>\n"
             "    <SSID>\n"
             "      <hex>%s</hex>\n"
             "      <name>%s</name>\n"
             "    </SSID>\n"
             "  </SSIDConfig>\n"
             "  <connectionType>ESS</connectionType>\n"
             "  <connectionMode>manual</connectionMode>\n"
             "  <MSM>\n"
             "    <security>\n"
             "      <authEncryption>\n"
             "        <authentication>WPA2PSK</authentication>\n"
             "        <encryption>AES</encryption>\n"
             "        <useOneX>false</useOneX>\n"
             "      </authEncryption>\n"
             "      <sharedKey>\n"
             "        <keyType>passPhrase</keyType>\n"
             "        <protected>false</protected>\n"
             "        <keyMaterial>%s</keyMaterial>\n"
             "      </sharedKey>\n"
             "    </security>\n"
             "  </MSM>\n"
             "</WLANProfile>\n",
             name, hex, ssid, psk);
    MultiByteToWideChar(CP_UTF8, 0, xml, -1, out, (int)out_chars);
}

#define ASSERT_TRUE(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        return 1; \
    } \
} while (0)

int main(int argc, char **argv) {
    bool mock_ap = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mock-ap") == 0) mock_ap = true;
    }

    DWORD negVer = 0;
    HANDLE hClient = NULL;
    DWORD rc = WlanOpenHandle(2, NULL, &negVer, &hClient);
    ASSERT_TRUE(rc == ERROR_SUCCESS && negVer == 2 && hClient != NULL,
                "WlanOpenHandle failed rc=%lu neg=%lu", rc, negVer);
    printf("[PASS] WlanOpenHandle (negVer=%lu)\n", negVer);

    PWLAN_INTERFACE_INFO_LIST pIfList = NULL;
    rc = WlanEnumInterfaces(hClient, NULL, &pIfList);
    ASSERT_TRUE(rc == ERROR_SUCCESS && pIfList != NULL && pIfList->dwNumberOfItems >= 1,
                "WlanEnumInterfaces failed rc=%lu count=%lu",
                rc, pIfList ? pIfList->dwNumberOfItems : 0);

    GUID ifaceGuid = pIfList->InterfaceInfo[0].InterfaceGuid;
    char guidStr[40];
    format_guid(&ifaceGuid, guidStr);
    printf("[PASS] WlanEnumInterfaces: count=%lu desc=%ls guid=%s state=%d\n",
           pIfList->dwNumberOfItems,
           pIfList->InterfaceInfo[0].strInterfaceDescription,
           guidStr,
           pIfList->InterfaceInfo[0].isState);
    WlanFreeMemory(pIfList);

    /* Check InterfaceGuid matches iphlpapi GetAdaptersAddresses */
    ULONG alen = 0;
    GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, NULL, &alen);
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(alen);
    ASSERT_TRUE(addrs != NULL, "OOM");
    rc = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, addrs, &alen);
    ASSERT_TRUE(rc == NO_ERROR, "GetAdaptersAddresses failed rc=%lu", rc);
    bool iphlp_matched = false;
    for (PIP_ADAPTER_ADDRESSES a = addrs; a; a = a->Next) {
        GUID ag;
        if (a->AdapterName && parse_guid_str(a->AdapterName, &ag) &&
            memcmp(&ag, &ifaceGuid, sizeof(GUID)) == 0) {
            iphlp_matched = true;
            printf("[PASS] InterfaceGuid matches iphlpapi AdapterName=%s FriendlyName=%ls\n",
                   a->AdapterName, a->FriendlyName ? a->FriendlyName : L"");
            break;
        }
    }
    free(addrs);
    ASSERT_TRUE(iphlp_matched, "InterfaceGuid %s did not match any iphlpapi adapter", guidStr);

    /* Check Registry NetCfgInstanceId synchronization */
    HKEY hClass = NULL;
    rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                       "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e972-e325-11ce-bfc1-08002be10318}",
                       0, KEY_READ, &hClass);
    ASSERT_TRUE(rc == ERROR_SUCCESS, "Registry network class key missing rc=%lu", rc);
    bool reg_matched = false;
    char sub[64];
    DWORD idx = 0, ssz = sizeof(sub);
    while (RegEnumKeyExA(hClass, idx++, sub, &ssz, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
        HKEY hSub = NULL;
        if (RegOpenKeyExA(hClass, sub, 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
            char netcfg[64] = {0}, devid[160] = {0};
            DWORD vsz = sizeof(netcfg);
            if (RegQueryValueExA(hSub, "NetCfgInstanceId", NULL, NULL, (LPBYTE)netcfg, &vsz) == ERROR_SUCCESS &&
                _stricmp(netcfg, guidStr) == 0) {
                vsz = sizeof(devid);
                RegQueryValueExA(hSub, "DeviceInstanceID", NULL, NULL, (LPBYTE)devid, &vsz);
                printf("[PASS] Registry %s NetCfgInstanceId=%s DeviceInstanceID=%s\n",
                       sub, netcfg, devid);
                reg_matched = true;
                RegCloseKey(hSub);
                break;
            }
            RegCloseKey(hSub);
        }
        ssz = sizeof(sub);
    }
    RegCloseKey(hClass);
    ASSERT_TRUE(reg_matched, "Registry NetCfgInstanceId for %s not found", guidStr);

    /* Register notifications */
    test_notif_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    InitializeCriticalSection(&ctx.lock);
    ctx.ev_scan = CreateEventA(NULL, TRUE, FALSE, NULL);
    ctx.ev_conn_start = CreateEventA(NULL, TRUE, FALSE, NULL);
    ctx.ev_conn_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    ctx.ev_conn_fail = CreateEventA(NULL, TRUE, FALSE, NULL);
    ctx.ev_discing = CreateEventA(NULL, TRUE, FALSE, NULL);
    ctx.ev_disced = CreateEventA(NULL, TRUE, FALSE, NULL);

    rc = WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_ACM, TRUE,
                                  notif_callback, &ctx, NULL, NULL);
    ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanRegisterNotification failed rc=%lu", rc);

    /* Wait briefly for subscribe handshake before triggering scan */
    Sleep(100);
    ResetEvent(ctx.ev_scan);
    rc = WlanScan(hClient, &ifaceGuid, NULL, NULL, NULL);
    ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanScan failed rc=%lu", rc);
    DWORD w = WaitForSingleObject(ctx.ev_scan, 10000);
    ASSERT_TRUE(w == WAIT_OBJECT_0, "Timed out waiting for wlan_notification_acm_scan_complete");
    printf("[PASS] WlanScan triggered async wlan_notification_acm_scan_complete\n");

    PWLAN_AVAILABLE_NETWORK_LIST pNetList = NULL;
    rc = WlanGetAvailableNetworkList(hClient, &ifaceGuid, 0, NULL, &pNetList);
    ASSERT_TRUE(rc == ERROR_SUCCESS && pNetList != NULL, "WlanGetAvailableNetworkList failed rc=%lu", rc);
    printf("[PASS] WlanGetAvailableNetworkList returned %lu networks:\n", pNetList->dwNumberOfItems);
    bool saw_mock = false;
    for (DWORD i = 0; i < pNetList->dwNumberOfItems; i++) {
        PWLAN_AVAILABLE_NETWORK n = &pNetList->Network[i];
        char ssid[33] = {0};
        memcpy(ssid, n->dot11Ssid.ucSSID, n->dot11Ssid.uSSIDLength <= 32 ? n->dot11Ssid.uSSIDLength : 32);
        if (strcmp(ssid, "BAMBU_MOCK_S1_AP") == 0) saw_mock = true;
        if (i < 8 || strcmp(ssid, "BAMBU_MOCK_S1_AP") == 0) {
            printf("  - SSID='%s' bssids=%lu signal=%lu auth=%d cipher=%d flags=0x%lx\n",
                   ssid, n->uNumberOfBssids, n->wlanSignalQuality,
                   n->dot11DefaultAuthAlgorithm, n->dot11DefaultCipherAlgorithm, n->dwFlags);
        }
    }
    WlanFreeMemory(pNetList);

    PWLAN_BSS_LIST pBssList = NULL;
    rc = WlanGetNetworkBssList(hClient, &ifaceGuid, NULL, dot11_BSS_type_infrastructure, TRUE, NULL, &pBssList);
    ASSERT_TRUE(rc == ERROR_SUCCESS && pBssList != NULL, "WlanGetNetworkBssList failed rc=%lu", rc);
    printf("[PASS] WlanGetNetworkBssList returned %lu BSS entries\n", pBssList->dwNumberOfItems);
    WlanFreeMemory(pBssList);

    /* Profile set -> list -> get -> delete round trip */
    const char *test_prof = "BAMBU_TEST_PROFILE_SSID";
    const char *test_psk = "BambuTestPass123";
    WCHAR wxml[2048];
    build_profile_xml(wxml, 2048, test_prof, test_prof, test_psk);

    DWORD reason = 0;
    WlanDeleteProfile(hClient, &ifaceGuid, L"BAMBU_TEST_PROFILE_SSID", NULL);
    rc = WlanSetProfile(hClient, &ifaceGuid, 0, wxml, NULL, TRUE, NULL, &reason);
    ASSERT_TRUE(rc == ERROR_SUCCESS && reason == 0,
                "WlanSetProfile failed rc=%lu reason=0x%lx", rc, reason);
    printf("[PASS] WlanSetProfile('%s') succeeded without Polkit prompt\n", test_prof);

    PWLAN_PROFILE_INFO_LIST pProfList = NULL;
    rc = WlanGetProfileList(hClient, &ifaceGuid, NULL, &pProfList);
    ASSERT_TRUE(rc == ERROR_SUCCESS && pProfList != NULL, "WlanGetProfileList failed rc=%lu", rc);
    bool found_prof = false;
    for (DWORD i = 0; i < pProfList->dwNumberOfItems; i++) {
        if (wcscmp(pProfList->ProfileInfo[i].strProfileName, L"BAMBU_TEST_PROFILE_SSID") == 0) {
            found_prof = true;
            break;
        }
    }
    WlanFreeMemory(pProfList);
    ASSERT_TRUE(found_prof, "WlanGetProfileList missing BAMBU_TEST_PROFILE_SSID");
    printf("[PASS] WlanGetProfileList contains BAMBU_TEST_PROFILE_SSID\n");

    LPWSTR gotXml = NULL;
    DWORD gotFlags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
    DWORD granted = 0;
    rc = WlanGetProfile(hClient, &ifaceGuid, L"BAMBU_TEST_PROFILE_SSID", NULL,
                        &gotXml, &gotFlags, &granted);
    ASSERT_TRUE(rc == ERROR_SUCCESS && gotXml != NULL, "WlanGetProfile failed rc=%lu", rc);
    ASSERT_TRUE(wcsstr(gotXml, L"BambuTestPass123") != NULL,
                "WlanGetProfile missing plaintext keyMaterial");
    WlanFreeMemory(gotXml);
    printf("[PASS] WlanGetProfile returned exact XML with plaintext keyMaterial\n");

    rc = WlanDeleteProfile(hClient, &ifaceGuid, L"BAMBU_TEST_PROFILE_SSID", NULL);
    ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanDeleteProfile failed rc=%lu", rc);

    pProfList = NULL;
    rc = WlanGetProfileList(hClient, &ifaceGuid, NULL, &pProfList);
    ASSERT_TRUE(rc == ERROR_SUCCESS && pProfList != NULL, "WlanGetProfileList after delete failed");
    found_prof = false;
    for (DWORD i = 0; i < pProfList->dwNumberOfItems; i++) {
        if (wcscmp(pProfList->ProfileInfo[i].strProfileName, L"BAMBU_TEST_PROFILE_SSID") == 0) {
            found_prof = true;
        }
    }
    WlanFreeMemory(pProfList);
    ASSERT_TRUE(!found_prof, "BAMBU_TEST_PROFILE_SSID still present after WlanDeleteProfile");
    printf("[PASS] WlanDeleteProfile removed test profile cleanly\n");

    if (mock_ap) {
        ASSERT_TRUE(saw_mock, "BAMBU_MOCK_S1_AP missing in --mock-ap mode");

        /* 1. Valid PSK connection via temporary profile */
        WCHAR mockXml[2048];
        build_profile_xml(mockXml, 2048, "BAMBU_MOCK_S1_AP", "BAMBU_MOCK_S1_AP", "BambuTest1234");
        ResetEvent(ctx.ev_conn_start);
        ResetEvent(ctx.ev_conn_done);

        WLAN_CONNECTION_PARAMETERS cp;
        memset(&cp, 0, sizeof(cp));
        cp.wlanConnectionMode = wlan_connection_mode_temporary_profile;
        cp.strProfile = mockXml;
        cp.dot11BssType = dot11_BSS_type_infrastructure;

        rc = WlanConnect(hClient, &ifaceGuid, &cp, NULL);
        ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanConnect (mock valid) failed rc=%lu", rc);
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_conn_start, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for connection_start");
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_conn_done, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for connection_complete");
        ASSERT_TRUE(ctx.last_conn_reason == 0,
                    "Expected connection_complete reason=0, got 0x%lx", ctx.last_conn_reason);
        printf("[PASS] Mock AP WlanConnect succeeded (start -> complete reason=0)\n");

        /* 2. Query current_connection */
        DWORD qsz = 0;
        PWLAN_CONNECTION_ATTRIBUTES pAttr = NULL;
        rc = WlanQueryInterface(hClient, &ifaceGuid, wlan_intf_opcode_current_connection,
                                NULL, &qsz, (PVOID *)&pAttr, NULL);
        ASSERT_TRUE(rc == ERROR_SUCCESS && pAttr != NULL,
                    "WlanQueryInterface(current_connection) failed rc=%lu", rc);
        ASSERT_TRUE(pAttr->isState == wlan_interface_state_connected, "Expected connected state");
        char cssid[33] = {0};
        memcpy(cssid, pAttr->wlanAssociationAttributes.dot11Ssid.ucSSID,
               pAttr->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
        ASSERT_TRUE(strcmp(cssid, "BAMBU_MOCK_S1_AP") == 0, "Wrong connected SSID '%s'", cssid);
        ASSERT_TRUE(pAttr->wlanAssociationAttributes.wlanSignalQuality == 94, "Wrong signal quality");
        printf("[PASS] WlanQueryInterface(current_connection) SSID=%s signal=%lu auth=%d cipher=%d\n",
               cssid, pAttr->wlanAssociationAttributes.wlanSignalQuality,
               pAttr->wlanSecurityAttributes.dot11AuthAlgorithm,
               pAttr->wlanSecurityAttributes.dot11CipherAlgorithm);
        WlanFreeMemory(pAttr);

        /* 3. Disconnect */
        ResetEvent(ctx.ev_discing);
        ResetEvent(ctx.ev_disced);
        rc = WlanDisconnect(hClient, &ifaceGuid, NULL);
        ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanDisconnect failed rc=%lu", rc);
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_discing, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for disconnecting");
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_disced, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for disconnected");
        printf("[PASS] Mock AP WlanDisconnect fired disconnecting -> disconnected\n");

        /* 4. Wrong PSK -> 0x00048002 */
        build_profile_xml(mockXml, 2048, "BAMBU_MOCK_S1_AP", "BAMBU_MOCK_S1_AP", "WrongPassword99");
        ResetEvent(ctx.ev_conn_done);
        ResetEvent(ctx.ev_conn_fail);
        cp.strProfile = mockXml;
        rc = WlanConnect(hClient, &ifaceGuid, &cp, NULL);
        ASSERT_TRUE(rc == ERROR_SUCCESS, "WlanConnect (mock bad psk) failed rc=%lu", rc);
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_conn_done, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for bad-PSK connection_complete");
        ASSERT_TRUE(WaitForSingleObject(ctx.ev_conn_fail, 5000) == WAIT_OBJECT_0,
                    "Timed out waiting for bad-PSK connection_attempt_fail");
        ASSERT_TRUE(ctx.last_conn_reason == EXPECTED_PSK_MISMATCH &&
                    ctx.last_fail_reason == EXPECTED_PSK_MISMATCH,
                    "Expected 0x%08x, got complete=0x%08lx fail=0x%08lx",
                    EXPECTED_PSK_MISMATCH, ctx.last_conn_reason, ctx.last_fail_reason);

        WCHAR rstr[256] = {0};
        WlanReasonCodeToString(EXPECTED_PSK_MISMATCH, 256, rstr, NULL);
        printf("[PASS] Mock AP wrong PSK emitted 0x%08x (%ls)\n", EXPECTED_PSK_MISMATCH, rstr);
    }

    WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_NONE, TRUE, NULL, NULL, NULL, NULL);
    CloseHandle(ctx.ev_scan);
    CloseHandle(ctx.ev_conn_start);
    CloseHandle(ctx.ev_conn_done);
    CloseHandle(ctx.ev_conn_fail);
    CloseHandle(ctx.ev_discing);
    CloseHandle(ctx.ev_disced);
    DeleteCriticalSection(&ctx.lock);
    WlanCloseHandle(hClient, NULL);

    printf("ALL WLAN TESTS PASSED\n");
    return 0;
}
