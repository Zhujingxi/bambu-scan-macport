#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <iphlpapi.h>
#include <windows.h>
#include <wlanapi.h>
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bambuscan_protocol.h"
#include "bs_wlan_wire.h"
#include "unixlib.h"

/* Compile-time ABI checks verified against scan_device.dll and userinterface_b.dll */
_Static_assert(sizeof(WLAN_INTERFACE_INFO) == 0x214, "WLAN_INTERFACE_INFO size mismatch");
_Static_assert(offsetof(WLAN_INTERFACE_INFO_LIST, InterfaceInfo) == 8, "WLAN_INTERFACE_INFO_LIST offset mismatch");
_Static_assert(offsetof(WLAN_INTERFACE_INFO, isState) == 0x210, "WLAN_INTERFACE_INFO.isState offset mismatch");

_Static_assert(sizeof(WLAN_AVAILABLE_NETWORK) == 0x274, "WLAN_AVAILABLE_NETWORK size mismatch");
_Static_assert(offsetof(WLAN_AVAILABLE_NETWORK_LIST, Network) == 8, "WLAN_AVAILABLE_NETWORK_LIST offset mismatch");
_Static_assert(offsetof(WLAN_AVAILABLE_NETWORK, dot11Ssid) == 0x200, "WLAN_AVAILABLE_NETWORK.dot11Ssid offset mismatch");
_Static_assert(offsetof(WLAN_AVAILABLE_NETWORK, wlanSignalQuality) == 0x25C, "WLAN_AVAILABLE_NETWORK.wlanSignalQuality offset mismatch");
_Static_assert(offsetof(WLAN_AVAILABLE_NETWORK, dwFlags) == 0x26C, "WLAN_AVAILABLE_NETWORK.dwFlags offset mismatch");

_Static_assert(sizeof(WLAN_CONNECTION_ATTRIBUTES) == 0x25C, "WLAN_CONNECTION_ATTRIBUTES size mismatch");
_Static_assert(offsetof(WLAN_CONNECTION_ATTRIBUTES, wlanAssociationAttributes) +
                   offsetof(WLAN_ASSOCIATION_ATTRIBUTES, dot11Ssid) == 0x208,
               "WLAN_CONNECTION_ATTRIBUTES.dot11Ssid offset mismatch");

_Static_assert(sizeof(WLAN_PROFILE_INFO) == 0x204, "WLAN_PROFILE_INFO size mismatch");
_Static_assert(offsetof(WLAN_PROFILE_INFO_LIST, ProfileInfo) == 8, "WLAN_PROFILE_INFO_LIST offset mismatch");
_Static_assert(offsetof(WLAN_PROFILE_INFO, dwFlags) == 0x200, "WLAN_PROFILE_INFO.dwFlags offset mismatch");

_Static_assert(sizeof(WLAN_NOTIFICATION_DATA) == 0x28, "WLAN_NOTIFICATION_DATA size mismatch");
_Static_assert(offsetof(WLAN_NOTIFICATION_DATA, InterfaceGuid) == 8, "WLAN_NOTIFICATION_DATA.InterfaceGuid offset mismatch");
_Static_assert(offsetof(WLAN_NOTIFICATION_DATA, dwDataSize) == 0x18, "WLAN_NOTIFICATION_DATA.dwDataSize offset mismatch");
_Static_assert(offsetof(WLAN_NOTIFICATION_DATA, pData) == 0x20, "WLAN_NOTIFICATION_DATA.pData offset mismatch");

_Static_assert(offsetof(WLAN_CONNECTION_NOTIFICATION_DATA, dot11Ssid) == 0x204,
               "WLAN_CONNECTION_NOTIFICATION_DATA.dot11Ssid offset mismatch");
_Static_assert(offsetof(WLAN_CONNECTION_NOTIFICATION_DATA, wlanReasonCode) == 0x230,
               "WLAN_CONNECTION_NOTIFICATION_DATA.wlanReasonCode offset mismatch");

_Static_assert(offsetof(WLAN_MSM_NOTIFICATION_DATA, dot11Ssid) == 0x204,
               "WLAN_MSM_NOTIFICATION_DATA.dot11Ssid offset mismatch");
_Static_assert(offsetof(WLAN_MSM_NOTIFICATION_DATA, wlanReasonCode) == 0x240,
               "WLAN_MSM_NOTIFICATION_DATA.wlanReasonCode offset mismatch");

_Static_assert(wlan_notification_acm_scan_complete == 7, "ACM scan_complete code mismatch");
_Static_assert(wlan_notification_acm_connection_complete == 10, "ACM connection_complete code mismatch");
_Static_assert(wlan_notification_acm_connection_attempt_fail == 11, "ACM connection_attempt_fail code mismatch");
_Static_assert(wlan_notification_acm_disconnected == 21, "ACM disconnected code mismatch");

/* ---------- Wine Unixlib Plumbing ---------- */

extern IMAGE_DOS_HEADER __ImageBase;

typedef ULONG (NTAPI *wine_unix_call_dispatcher_t)(UINT64 handle, UINT op, PVOID args);
typedef LONG (NTAPI *nt_query_virtual_memory_t)(HANDLE, PVOID, UINT, PVOID, SIZE_T, PSIZE_T);

#define BS_MEMORY_WINE_UNIX_FUNCS 1000u

static INIT_ONCE g_unix_once = INIT_ONCE_STATIC_INIT;
static UINT64 g_unixlib_handle = 0;
static wine_unix_call_dispatcher_t g_unix_dispatcher = NULL;

static BOOL CALLBACK init_unixlib_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return TRUE;

    nt_query_virtual_memory_t pNtQueryVirtualMemory =
        (nt_query_virtual_memory_t)(void *)GetProcAddress(ntdll, "NtQueryVirtualMemory");
    wine_unix_call_dispatcher_t *ppDispatcher =
        (wine_unix_call_dispatcher_t *)(void *)GetProcAddress(ntdll, "__wine_unix_call_dispatcher");

    if (!pNtQueryVirtualMemory || !ppDispatcher) return TRUE;

    UINT64 handle = 0;
    LONG st = pNtQueryVirtualMemory((HANDLE)(INT_PTR)-1, &__ImageBase,
                                    BS_MEMORY_WINE_UNIX_FUNCS,
                                    &handle, sizeof(handle), NULL);
    if (st == 0 && handle != 0 && *ppDispatcher != NULL) {
        g_unixlib_handle = handle;
        g_unix_dispatcher = *ppDispatcher;
    }
    return TRUE;
}

static DWORD call_unix(enum WlanUnixFunc fn, WlanUnixParams *params) {
    InitOnceExecuteOnce(&g_unix_once, init_unixlib_cb, NULL, NULL);
    if (!g_unix_dispatcher || g_unixlib_handle == 0) {
        params->bs_status = BS_ERR_IO;
        params->win32_error = ERROR_SERVICE_NOT_ACTIVE;
        return ERROR_SERVICE_NOT_ACTIVE;
    }
    ULONG st = g_unix_dispatcher(g_unixlib_handle, (UINT)fn, params);
    if (st != 0) {
        return ERROR_GEN_FAILURE;
    }
    return params->win32_error;
}

/* ---------- Managed Allocation Header for WlanFreeMemory ---------- */

#define WLAN_ALLOC_MAGIC 0x4253574C414E414Cull

typedef struct __attribute__((aligned(16))) WlanAllocHeader {
    uint64_t magic;
    uint64_t size;
} WlanAllocHeader;

static PVOID wlan_alloc_zero(SIZE_T bytes) {
    if (bytes == 0) bytes = 1;
    WlanAllocHeader *hdr = (WlanAllocHeader *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WlanAllocHeader) + bytes);
    if (!hdr) return NULL;
    hdr->magic = WLAN_ALLOC_MAGIC;
    hdr->size = (uint64_t)bytes;
    return (PVOID)(hdr + 1);
}

VOID WINAPI WlanFreeMemory(PVOID pMemory) {
    if (!pMemory) return;
    WlanAllocHeader *hdr = ((WlanAllocHeader *)pMemory) - 1;
    if (hdr->magic == WLAN_ALLOC_MAGIC) {
        hdr->magic = 0;
        HeapFree(GetProcessHeap(), 0, hdr);
    }
}

PVOID WINAPI WlanAllocateMemory(DWORD dwMemorySize) {
    return wlan_alloc_zero((SIZE_T)dwMemorySize);
}

/* ---------- UTF-8 / UTF-16 Helpers ---------- */

static void utf8_to_wide_fixed(const char *src, WCHAR *dst, size_t dst_chars) {
    if (!dst || dst_chars == 0) return;
    dst[0] = L'\0';
    if (!src || src[0] == '\0') return;
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, (int)dst_chars);
    if (n <= 0) {
        dst[dst_chars - 1] = L'\0';
    }
}

static char *wide_to_utf8_alloc(LPCWSTR src, uint32_t *out_len_with_nul) {
    if (!src) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, src, -1, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    char *buf = (char *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)need);
    if (!buf) return NULL;
    int written = WideCharToMultiByte(CP_UTF8, 0, src, -1, buf, need, NULL, NULL);
    if (written <= 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    if (out_len_with_nul) *out_len_with_nul = (uint32_t)written;
    return buf;
}

static void copy_ssid_to_dot11(const char *ssid_c, uint32_t ssid_len, PDOT11_SSID out_ssid) {
    if (!out_ssid) return;
    memset(out_ssid, 0, sizeof(*out_ssid));
    if (!ssid_c) return;
    uint32_t n = ssid_len;
    if (n == 0) {
        n = (uint32_t)strnlen(ssid_c, DOT11_SSID_MAX_LENGTH);
    }
    if (n > DOT11_SSID_MAX_LENGTH) n = DOT11_SSID_MAX_LENGTH;
    out_ssid->uSSIDLength = n;
    if (n > 0) memcpy(out_ssid->ucSSID, ssid_c, n);
}

/* ---------- Client Handle Table & Async Notification Dispatcher ---------- */

#define MAX_WLAN_CLIENTS 64

typedef struct WlanNotifItem {
    DWORD source;
    DWORD code;
    GUID  guid;
    DWORD data_size;
    PVOID data;
    struct WlanNotifItem *next;
} WlanNotifItem;

typedef struct WlanClientSlot {
    BOOL                      in_use;
    BOOL                      closing;
    DWORD                     version;
    DWORD                     notif_source;
    BOOL                      ignore_dup;
    WLAN_NOTIFICATION_CALLBACK callback;
    PVOID                     callback_ctx;
    HANDLE                    notify_thread;
    DWORD                     notify_tid;
    HANDLE                    notify_event;
    BOOL                      notify_stop;
    WlanNotifItem            *q_head;
    WlanNotifItem            *q_tail;
} WlanClientSlot;

static CRITICAL_SECTION g_clients_cs;
static BOOL g_cs_init = FALSE;
static WlanClientSlot g_clients[MAX_WLAN_CLIENTS];

/* ---------- Windows Adapter GUID <-> CoreWLAN Unix GUID Map ---------- */

typedef struct WlanGuidMapEntry {
    BOOL    valid;
    GUID    win_guid;
    uint8_t unix_guid[16];
} WlanGuidMapEntry;

static WlanGuidMapEntry g_guid_map[BS_MAX_WLAN_IFACES];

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

static int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static BOOL parse_hex_uint(const char *s, int digits, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < digits; ++i) {
        int d = hex_digit_val(s[i]);
        if (d < 0) return FALSE;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return TRUE;
}

static BOOL parse_braced_guid(const char *s, GUID *out) {
    if (!s || !out) return FALSE;
    if (strlen(s) != 38) return FALSE;
    if (s[0] != '{' || s[9] != '-' || s[14] != '-' ||
        s[19] != '-' || s[24] != '-' || s[37] != '}') {
        return FALSE;
    }
    uint32_t d1 = 0, d2 = 0, d3 = 0;
    if (!parse_hex_uint(s + 1, 8, &d1) ||
        !parse_hex_uint(s + 10, 4, &d2) ||
        !parse_hex_uint(s + 15, 4, &d3)) {
        return FALSE;
    }
    GUID g;
    memset(&g, 0, sizeof(g));
    g.Data1 = (unsigned long)d1;
    g.Data2 = (unsigned short)d2;
    g.Data3 = (unsigned short)d3;
    static const int byte_offsets[8] = {20, 22, 25, 27, 29, 31, 33, 35};
    for (int i = 0; i < 8; ++i) {
        uint32_t b = 0;
        if (!parse_hex_uint(s + byte_offsets[i], 2, &b)) return FALSE;
        g.Data4[i] = (unsigned char)b;
    }
    *out = g;
    return TRUE;
}

static void resolve_iphlpapi_guid(const BsWlanInterfaceWire *src, GUID *out_guid) {
    if (!src || !out_guid) return;

    ULONG buf_len = 16384;
    PIP_ADAPTER_ADDRESSES addrs = NULL;
    ULONG gaa_rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 4; ++attempt) {
        addrs = (PIP_ADAPTER_ADDRESSES)HeapAlloc(GetProcessHeap(), 0, buf_len);
        if (!addrs) break;
        gaa_rc = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX, NULL, addrs, &buf_len);
        if (gaa_rc != ERROR_BUFFER_OVERFLOW) break;
        HeapFree(GetProcessHeap(), 0, addrs);
        addrs = NULL;
    }

    if (gaa_rc == NO_ERROR && addrs != NULL) {
        GUID best_guid;
        memset(&best_guid, 0, sizeof(best_guid));
        int best_prio = 99; /* 1 = exact MAC, 2 = bsd_name match, 3 = IEEE 802.11 */

        for (PIP_ADAPTER_ADDRESSES aa = addrs; aa != NULL; aa = aa->Next) {
            GUID g;
            if (!parse_braced_guid(aa->AdapterName, &g)) {
                continue;
            }
            int prio = 99;
            if (src->hw_mac_valid && aa->PhysicalAddressLength == 6u &&
                memcmp(aa->PhysicalAddress, src->hw_mac, 6) == 0) {
                prio = 1;
            } else if (src->bsd_name[0] != '\0') {
                char *fn_utf8 = wide_to_utf8_alloc(aa->FriendlyName, NULL);
                if (fn_utf8 && ascii_stricmp(fn_utf8, src->bsd_name) == 0) {
                    prio = 2;
                }
                if (fn_utf8) HeapFree(GetProcessHeap(), 0, fn_utf8);

                if (prio > 2) {
                    char *desc_utf8 = wide_to_utf8_alloc(aa->Description, NULL);
                    if (desc_utf8 && ascii_stricmp(desc_utf8, src->bsd_name) == 0) {
                        prio = 2;
                    }
                    if (desc_utf8) HeapFree(GetProcessHeap(), 0, desc_utf8);
                }
            }
            if (prio > 3 && aa->IfType == IF_TYPE_IEEE80211) {
                prio = 3;
            }
            if (prio < best_prio) {
                best_prio = prio;
                best_guid = g;
                if (best_prio == 1) break;
            }
        }
        HeapFree(GetProcessHeap(), 0, addrs);
        if (best_prio <= 3) {
            *out_guid = best_guid;
            return;
        }
    } else if (addrs) {
        HeapFree(GetProcessHeap(), 0, addrs);
    }

    memcpy(out_guid, src->guid, 16);
}

static void record_guid_mapping(const GUID *win_guid, const uint8_t unix_guid[16]) {
    if (!win_guid || !g_cs_init) return;
    EnterCriticalSection(&g_clients_cs);
    int free_idx = -1;
    for (int i = 0; i < (int)BS_MAX_WLAN_IFACES; ++i) {
        if (g_guid_map[i].valid) {
            if (memcmp(g_guid_map[i].unix_guid, unix_guid, 16) == 0 ||
                memcmp(&g_guid_map[i].win_guid, win_guid, sizeof(GUID)) == 0) {
                g_guid_map[i].win_guid = *win_guid;
                memcpy(g_guid_map[i].unix_guid, unix_guid, 16);
                LeaveCriticalSection(&g_clients_cs);
                return;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    int slot = (free_idx >= 0) ? free_idx : 0;
    g_guid_map[slot].valid = TRUE;
    g_guid_map[slot].win_guid = *win_guid;
    memcpy(g_guid_map[slot].unix_guid, unix_guid, 16);
    LeaveCriticalSection(&g_clients_cs);
}

static void translate_win_to_unix_guid(const GUID *win_guid, uint8_t out_unix[16]) {
    if (!win_guid) {
        memset(out_unix, 0, 16);
        return;
    }
    if (g_cs_init) {
        EnterCriticalSection(&g_clients_cs);
        for (int i = 0; i < (int)BS_MAX_WLAN_IFACES; ++i) {
            if (g_guid_map[i].valid &&
                memcmp(&g_guid_map[i].win_guid, win_guid, sizeof(GUID)) == 0) {
                memcpy(out_unix, g_guid_map[i].unix_guid, 16);
                LeaveCriticalSection(&g_clients_cs);
                return;
            }
        }
        LeaveCriticalSection(&g_clients_cs);
    }
    memcpy(out_unix, win_guid, 16);
}

/* Synthetic magic pointer encoding for HANDLE validation */
#define HANDLE_FROM_INDEX(i) ((HANDLE)(ULONG_PTR)(0x574C0000u + (ULONG_PTR)(i)))
#define INDEX_FROM_HANDLE(h) ((int)((ULONG_PTR)(h) - 0x574C0000u))

static WlanClientSlot *lookup_client_locked(HANDLE h) {
    ULONG_PTR v = (ULONG_PTR)h;
    if (v < 0x574C0000u) return NULL;
    int idx = INDEX_FROM_HANDLE(h);
    if (idx < 0 || idx >= MAX_WLAN_CLIENTS) return NULL;
    if (!g_clients[idx].in_use || g_clients[idx].closing) return NULL;
    return &g_clients[idx];
}

static DWORD WINAPI notif_thread_proc(LPVOID param) {
    int idx = (int)(INT_PTR)param;
    for (;;) {
        EnterCriticalSection(&g_clients_cs);
        WlanClientSlot *slot = &g_clients[idx];
        while (!slot->notify_stop && slot->q_head == NULL) {
            HANDLE ev = slot->notify_event;
            LeaveCriticalSection(&g_clients_cs);
            if (!ev) return 0;
            WaitForSingleObject(ev, INFINITE);
            EnterCriticalSection(&g_clients_cs);
            slot = &g_clients[idx];
        }

        if (slot->notify_stop && slot->q_head == NULL) {
            LeaveCriticalSection(&g_clients_cs);
            return 0;
        }

        WlanNotifItem *item = slot->q_head;
        slot->q_head = item->next;
        if (!slot->q_head) slot->q_tail = NULL;

        WLAN_NOTIFICATION_CALLBACK cb = slot->callback;
        PVOID ctx = slot->callback_ctx;
        DWORD active_src = slot->notif_source;
        BOOL skip = slot->closing;
        LeaveCriticalSection(&g_clients_cs);

        if (!skip && cb != NULL && (active_src & item->source) != 0) {
            WLAN_NOTIFICATION_DATA nd;
            memset(&nd, 0, sizeof(nd));
            nd.NotificationSource = item->source;
            nd.NotificationCode = item->code;
            nd.InterfaceGuid = item->guid;
            nd.dwDataSize = item->data_size;
            nd.pData = item->data;
            cb(&nd, ctx);
        }

        if (item->data) HeapFree(GetProcessHeap(), 0, item->data);
        HeapFree(GetProcessHeap(), 0, item);
    }
}

static void emit_notification_all(const GUID *guid, DWORD source, DWORD code,
                                  const void *data, DWORD data_size) {
    if (!guid || !g_cs_init) return;

    EnterCriticalSection(&g_clients_cs);
    for (int i = 0; i < MAX_WLAN_CLIENTS; ++i) {
        WlanClientSlot *slot = &g_clients[i];
        if (!slot->in_use || slot->closing || !slot->callback) continue;
        if ((slot->notif_source & source) == 0) continue;

        WlanNotifItem *item = (WlanNotifItem *)HeapAlloc(
            GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WlanNotifItem));
        if (!item) continue;
        item->source = source;
        item->code = code;
        item->guid = *guid;
        if (data && data_size > 0) {
            item->data = HeapAlloc(GetProcessHeap(), 0, data_size);
            if (!item->data) {
                HeapFree(GetProcessHeap(), 0, item);
                continue;
            }
            memcpy(item->data, data, data_size);
            item->data_size = data_size;
        }
        if (slot->q_tail) {
            slot->q_tail->next = item;
            slot->q_tail = item;
        } else {
            slot->q_head = slot->q_tail = item;
        }
        if (slot->notify_event) SetEvent(slot->notify_event);
    }
    LeaveCriticalSection(&g_clients_cs);
}

static void flush_and_stop_client_locked(WlanClientSlot *slot, HANDLE *out_thread,
                                         DWORD *out_tid, HANDLE *out_event) {
    slot->notify_stop = TRUE;
    if (slot->notify_event) SetEvent(slot->notify_event);
    *out_thread = slot->notify_thread;
    *out_tid = slot->notify_tid;
    *out_event = slot->notify_event;
    slot->notify_thread = NULL;
    slot->notify_tid = 0;
    slot->notify_event = NULL;
    while (slot->q_head) {
        WlanNotifItem *it = slot->q_head;
        slot->q_head = it->next;
        if (it->data) HeapFree(GetProcessHeap(), 0, it->data);
        HeapFree(GetProcessHeap(), 0, it);
    }
    slot->q_tail = NULL;
}

/* ---------- 14 Exported WLANAPI Functions ---------- */

DWORD WINAPI WlanOpenHandle(DWORD dwClientVersion, PVOID pReserved,
                            PDWORD pdwNegotiatedVersion, PHANDLE phClientHandle) {
    if (pReserved != NULL || !pdwNegotiatedVersion || !phClientHandle) {
        return ERROR_INVALID_PARAMETER;
    }
    if (dwClientVersion == 0) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!g_cs_init) {
        return ERROR_DLL_INIT_FAILED;
    }

    EnterCriticalSection(&g_clients_cs);
    int found = -1;
    for (int i = 0; i < MAX_WLAN_CLIENTS; ++i) {
        if (!g_clients[i].in_use) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        LeaveCriticalSection(&g_clients_cs);
        return ERROR_TOO_MANY_OPEN_FILES;
    }

    memset(&g_clients[found], 0, sizeof(g_clients[found]));
    g_clients[found].in_use = TRUE;
    g_clients[found].version = (dwClientVersion == 1) ? 1u : 2u;
    *pdwNegotiatedVersion = g_clients[found].version;
    *phClientHandle = HANDLE_FROM_INDEX(found);
    LeaveCriticalSection(&g_clients_cs);
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanCloseHandle(HANDLE hClientHandle, PVOID pReserved) {
    if (pReserved != NULL) return ERROR_INVALID_PARAMETER;
    if (!hClientHandle || !g_cs_init) return ERROR_INVALID_HANDLE;

    EnterCriticalSection(&g_clients_cs);
    WlanClientSlot *slot = lookup_client_locked(hClientHandle);
    if (!slot) {
        LeaveCriticalSection(&g_clients_cs);
        return ERROR_INVALID_HANDLE;
    }
    slot->closing = TRUE;
    slot->callback = NULL;
    slot->notif_source = 0;
    HANDLE th = NULL;
    DWORD tid = 0;
    HANDLE ev = NULL;
    flush_and_stop_client_locked(slot, &th, &tid, &ev);
    slot->in_use = FALSE;
    slot->closing = FALSE;
    LeaveCriticalSection(&g_clients_cs);

    if (th) {
        if (tid != GetCurrentThreadId()) {
            WaitForSingleObject(th, 5000);
        }
        CloseHandle(th);
    }
    if (ev) CloseHandle(ev);
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanRegisterNotification(HANDLE hClientHandle, DWORD dwNotifSource,
                                      BOOL bIgnoreDuplicate,
                                      WLAN_NOTIFICATION_CALLBACK funcCallback,
                                      PVOID pCallbackContext, PVOID pReserved,
                                      PDWORD pdwPrevNotifSource) {
    if (pReserved != NULL || !g_cs_init) return ERROR_INVALID_PARAMETER;

    EnterCriticalSection(&g_clients_cs);
    WlanClientSlot *slot = lookup_client_locked(hClientHandle);
    if (!slot) {
        LeaveCriticalSection(&g_clients_cs);
        return ERROR_INVALID_HANDLE;
    }
    int idx = INDEX_FROM_HANDLE(hClientHandle);
    if (pdwPrevNotifSource) {
        *pdwPrevNotifSource = slot->notif_source;
    }

    if (dwNotifSource == WLAN_NOTIFICATION_SOURCE_NONE || funcCallback == NULL) {
        slot->notif_source = WLAN_NOTIFICATION_SOURCE_NONE;
        slot->callback = NULL;
        slot->callback_ctx = NULL;
        LeaveCriticalSection(&g_clients_cs);
        return ERROR_SUCCESS;
    }

    slot->notif_source = dwNotifSource;
    slot->ignore_dup = bIgnoreDuplicate;
    slot->callback = funcCallback;
    slot->callback_ctx = pCallbackContext;

    if (!slot->notify_event) {
        slot->notify_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!slot->notify_event) {
            LeaveCriticalSection(&g_clients_cs);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }
    if (!slot->notify_thread) {
        slot->notify_stop = FALSE;
        slot->notify_thread = CreateThread(NULL, 0, notif_thread_proc,
                                           (LPVOID)(INT_PTR)idx, 0, &slot->notify_tid);
        if (!slot->notify_thread) {
            LeaveCriticalSection(&g_clients_cs);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    LeaveCriticalSection(&g_clients_cs);
    return ERROR_SUCCESS;
}

static BOOL validate_client(HANDLE hClientHandle) {
    if (!hClientHandle || !g_cs_init) return FALSE;
    EnterCriticalSection(&g_clients_cs);
    BOOL ok = (lookup_client_locked(hClientHandle) != NULL);
    LeaveCriticalSection(&g_clients_cs);
    return ok;
}

DWORD WINAPI WlanEnumInterfaces(HANDLE hClientHandle, PVOID pReserved,
                                PWLAN_INTERFACE_INFO_LIST *ppInterfaceList) {
    if (pReserved != NULL || !ppInterfaceList) return ERROR_INVALID_PARAMETER;
    *ppInterfaceList = NULL;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanEnumResp *wire = (BsWlanEnumResp *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(BsWlanEnumResp));
    if (!wire) return ERROR_NOT_ENOUGH_MEMORY;

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.out_ptr = (uint64_t)(uintptr_t)wire;
    params.out_cap = (uint32_t)sizeof(*wire);

    DWORD err = call_unix(WLAN_UNIX_ENUM_INTERFACES, &params);
    if (err != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, wire);
        return err;
    }

    DWORD count = wire->count;
    if (count > BS_MAX_WLAN_IFACES) count = BS_MAX_WLAN_IFACES;
    /* offsetof, not sizeof: headers declare the trailing array as [] or [1]. */
    SIZE_T list_bytes = offsetof(WLAN_INTERFACE_INFO_LIST, InterfaceInfo) + (SIZE_T)count * sizeof(WLAN_INTERFACE_INFO);
    PWLAN_INTERFACE_INFO_LIST list = (PWLAN_INTERFACE_INFO_LIST)wlan_alloc_zero(list_bytes);
    if (!list) {
        HeapFree(GetProcessHeap(), 0, wire);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = count;
    list->dwIndex = 0;
    for (DWORD i = 0; i < count; ++i) {
        const BsWlanInterfaceWire *src = &wire->ifaces[i];
        PWLAN_INTERFACE_INFO dst = &list->InterfaceInfo[i];
        GUID win_guid;
        resolve_iphlpapi_guid(src, &win_guid);
        record_guid_mapping(&win_guid, src->guid);
        dst->InterfaceGuid = win_guid;
        dst->isState = (WLAN_INTERFACE_STATE)src->state;

        char desc[256];
        if (src->description[0]) {
            snprintf(desc, sizeof(desc), "%s", src->description);
        } else if (src->bsd_name[0]) {
            snprintf(desc, sizeof(desc), "Wi-Fi (%s)", src->bsd_name);
        } else {
            snprintf(desc, sizeof(desc), "Wi-Fi");
        }
        utf8_to_wide_fixed(desc, dst->strInterfaceDescription, 256);
    }

    HeapFree(GetProcessHeap(), 0, wire);
    *ppInterfaceList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanQueryInterface(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                WLAN_INTF_OPCODE OpCode, PVOID pReserved,
                                PDWORD pdwDataSize, PVOID *ppData,
                                PWLAN_OPCODE_VALUE_TYPE pWlanOpcodeValueType) {
    if (pReserved != NULL || !pInterfaceGuid || !pdwDataSize || !ppData) {
        return ERROR_INVALID_PARAMETER;
    }
    *pdwDataSize = 0;
    *ppData = NULL;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanInterfaceWire *wire = (BsWlanInterfaceWire *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(BsWlanInterfaceWire));
    if (!wire) return ERROR_NOT_ENOUGH_MEMORY;

    uint8_t unix_guid[16];
    translate_win_to_unix_guid(pInterfaceGuid, unix_guid);
    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)unix_guid;
    params.in_len = (uint32_t)sizeof(unix_guid);
    params.out_ptr = (uint64_t)(uintptr_t)wire;
    params.out_cap = (uint32_t)sizeof(*wire);

    DWORD err = call_unix(WLAN_UNIX_QUERY_INTERFACE, &params);
    if (err != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, wire);
        return err;
    }

    if (pWlanOpcodeValueType) {
        *pWlanOpcodeValueType = wlan_opcode_value_type_query_only;
    }

    DWORD ret = ERROR_SUCCESS;
    switch (OpCode) {
        case wlan_intf_opcode_autoconf_enabled:
        case wlan_intf_opcode_background_scan_enabled: {
            BOOL *val = (BOOL *)wlan_alloc_zero(sizeof(BOOL));
            if (!val) {
                ret = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            *val = TRUE;
            *ppData = val;
            *pdwDataSize = sizeof(BOOL);
            break;
        }
        case wlan_intf_opcode_interface_state: {
            WLAN_INTERFACE_STATE *st = (WLAN_INTERFACE_STATE *)wlan_alloc_zero(
                sizeof(WLAN_INTERFACE_STATE));
            if (!st) {
                ret = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            *st = (WLAN_INTERFACE_STATE)wire->state;
            *ppData = st;
            *pdwDataSize = sizeof(WLAN_INTERFACE_STATE);
            break;
        }
        case wlan_intf_opcode_channel_number: {
            ULONG *ch = (ULONG *)wlan_alloc_zero(sizeof(ULONG));
            if (!ch) {
                ret = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            *ch = (ULONG)wire->channel;
            *ppData = ch;
            *pdwDataSize = sizeof(ULONG);
            break;
        }
        case wlan_intf_opcode_rssi: {
            LONG *rssi = (LONG *)wlan_alloc_zero(sizeof(LONG));
            if (!rssi) {
                ret = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            *rssi = (wire->state == wlan_interface_state_connected)
                        ? ((LONG)(wire->signal_quality / 2u) - 100)
                        : -100;
            *ppData = rssi;
            *pdwDataSize = sizeof(LONG);
            break;
        }
        case wlan_intf_opcode_current_connection: {
            if (wire->state != wlan_interface_state_connected) {
                ret = ERROR_INVALID_STATE;
                break;
            }
            PWLAN_CONNECTION_ATTRIBUTES attr = (PWLAN_CONNECTION_ATTRIBUTES)wlan_alloc_zero(
                sizeof(WLAN_CONNECTION_ATTRIBUTES));
            if (!attr) {
                ret = ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            attr->isState = (WLAN_INTERFACE_STATE)wire->state;
            attr->wlanConnectionMode = wlan_connection_mode_profile;
            utf8_to_wide_fixed(wire->current_ssid[0] ? wire->current_ssid : "Wi-Fi",
                               attr->strProfileName, WLAN_MAX_NAME_LENGTH);
            copy_ssid_to_dot11(wire->current_ssid, 0,
                               &attr->wlanAssociationAttributes.dot11Ssid);
            attr->wlanAssociationAttributes.dot11BssType = dot11_BSS_type_infrastructure;
            memcpy(attr->wlanAssociationAttributes.dot11Bssid,
                   wire->bssid, sizeof(attr->wlanAssociationAttributes.dot11Bssid));
            attr->wlanAssociationAttributes.dot11PhyType =
                (DOT11_PHY_TYPE)(wire->phy_type ? wire->phy_type : dot11_phy_type_ht);
            attr->wlanAssociationAttributes.uDot11PhyIndex = 0;
            attr->wlanAssociationAttributes.wlanSignalQuality = wire->signal_quality;
            attr->wlanAssociationAttributes.ulRxRate = wire->rx_rate_kbps;
            attr->wlanAssociationAttributes.ulTxRate = wire->tx_rate_kbps;
            attr->wlanSecurityAttributes.bSecurityEnabled = wire->security_enabled ? TRUE : FALSE;
            attr->wlanSecurityAttributes.bOneXEnabled = FALSE;
            attr->wlanSecurityAttributes.dot11AuthAlgorithm =
                (DOT11_AUTH_ALGORITHM)(wire->auth_algo ? wire->auth_algo : DOT11_AUTH_ALGO_80211_OPEN);
            attr->wlanSecurityAttributes.dot11CipherAlgorithm =
                (DOT11_CIPHER_ALGORITHM)wire->cipher_algo;
            *ppData = attr;
            *pdwDataSize = sizeof(WLAN_CONNECTION_ATTRIBUTES);
            break;
        }
        default:
            ret = ERROR_NOT_SUPPORTED;
            break;
    }

    HeapFree(GetProcessHeap(), 0, wire);
    return ret;
}

DWORD WINAPI WlanScan(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                      const PDOT11_SSID pDot11Ssid, const PWLAN_RAW_DATA pIeData,
                      PVOID pReserved) {
    (void)pIeData;
    if (pReserved != NULL || !pInterfaceGuid) return ERROR_INVALID_PARAMETER;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanScanReq sreq;
    memset(&sreq, 0, sizeof(sreq));
    translate_win_to_unix_guid(pInterfaceGuid, sreq.guid);
    if (pDot11Ssid && pDot11Ssid->uSSIDLength > 0) {
        uint32_t len = pDot11Ssid->uSSIDLength;
        if (len > DOT11_SSID_MAX_LENGTH) len = DOT11_SSID_MAX_LENGTH;
        memcpy(sreq.ssid, pDot11Ssid->ucSSID, len);
        sreq.ssid_len = len;
    }

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)&sreq;
    params.in_len = (uint32_t)sizeof(sreq);

    DWORD err = call_unix(WLAN_UNIX_SCAN, &params);
    if (err == ERROR_SUCCESS) {
        emit_notification_all(pInterfaceGuid, WLAN_NOTIFICATION_SOURCE_ACM,
                              wlan_notification_acm_scan_complete, NULL, 0);
    } else if (err != ERROR_INVALID_HANDLE && err != ERROR_NOT_FOUND) {
        WLAN_REASON_CODE rc = params.reason_code ? params.reason_code : 0x38002u;
        emit_notification_all(pInterfaceGuid, WLAN_NOTIFICATION_SOURCE_ACM,
                              wlan_notification_acm_scan_fail, &rc, sizeof(rc));
    }
    return err;
}

DWORD WINAPI WlanGetAvailableNetworkList(HANDLE hClientHandle,
                                         const GUID *pInterfaceGuid,
                                         DWORD dwFlags, PVOID pReserved,
                                         PWLAN_AVAILABLE_NETWORK_LIST *ppAvailableNetworkList) {
    (void)dwFlags;
    if (pReserved != NULL || !pInterfaceGuid || !ppAvailableNetworkList) {
        return ERROR_INVALID_PARAMETER;
    }
    *ppAvailableNetworkList = NULL;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanNetworksResp *wire = (BsWlanNetworksResp *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(BsWlanNetworksResp));
    if (!wire) return ERROR_NOT_ENOUGH_MEMORY;

    uint8_t unix_guid[16];
    translate_win_to_unix_guid(pInterfaceGuid, unix_guid);
    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)unix_guid;
    params.in_len = (uint32_t)sizeof(unix_guid);
    params.out_ptr = (uint64_t)(uintptr_t)wire;
    params.out_cap = (uint32_t)sizeof(*wire);

    DWORD err = call_unix(WLAN_UNIX_GET_NETWORKS, &params);
    if (err != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, wire);
        return err;
    }

    DWORD count = wire->count;
    if (count > BS_MAX_WLAN_NETWORKS) count = BS_MAX_WLAN_NETWORKS;
    /* offsetof, not sizeof: headers declare the trailing array as [] or [1]. */
    SIZE_T list_bytes = offsetof(WLAN_AVAILABLE_NETWORK_LIST, Network) + (SIZE_T)count * sizeof(WLAN_AVAILABLE_NETWORK);
    PWLAN_AVAILABLE_NETWORK_LIST list = (PWLAN_AVAILABLE_NETWORK_LIST)wlan_alloc_zero(list_bytes);
    if (!list) {
        HeapFree(GetProcessHeap(), 0, wire);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = count;
    list->dwIndex = 0;
    for (DWORD i = 0; i < count; ++i) {
        const BsWlanNetworkWire *src = &wire->networks[i];
        PWLAN_AVAILABLE_NETWORK dst = &list->Network[i];
        utf8_to_wide_fixed(src->profile_name, dst->strProfileName, WLAN_MAX_NAME_LENGTH);
        copy_ssid_to_dot11(src->ssid, src->ssid_len, &dst->dot11Ssid);
        dst->dot11BssType = (DOT11_BSS_TYPE)(src->bss_type ? src->bss_type : dot11_BSS_type_infrastructure);
        dst->uNumberOfBssids = 1;
        dst->bNetworkConnectable = src->connectable ? TRUE : FALSE;
        dst->wlanNotConnectableReason = 0;
        dst->uNumberOfPhyTypes = 1;
        dst->dot11PhyTypes[0] = (DOT11_PHY_TYPE)dot11_phy_type_ht;
        dst->bMorePhyTypes = FALSE;
        dst->wlanSignalQuality = src->signal_quality;
        dst->bSecurityEnabled = src->security_enabled ? TRUE : FALSE;
        dst->dot11DefaultAuthAlgorithm =
            (DOT11_AUTH_ALGORITHM)(src->auth_algo ? src->auth_algo : DOT11_AUTH_ALGO_80211_OPEN);
        dst->dot11DefaultCipherAlgorithm = (DOT11_CIPHER_ALGORITHM)src->cipher_algo;
        dst->dwFlags = src->flags;
    }

    HeapFree(GetProcessHeap(), 0, wire);
    *ppAvailableNetworkList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanSetProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                            DWORD dwFlags, LPCWSTR strProfileXml,
                            LPCWSTR strAllUserProfileSecurity, BOOL bOverwrite,
                            PVOID pReserved, DWORD *pdwReasonCode) {
    (void)strAllUserProfileSecurity;
    if (pdwReasonCode) *pdwReasonCode = 0;
    if (pReserved != NULL || !pInterfaceGuid || !strProfileXml) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    uint32_t xml_len = 0;
    char *xml_utf8 = wide_to_utf8_alloc(strProfileXml, &xml_len);
    if (!xml_utf8 || xml_len == 0) {
        if (xml_utf8) HeapFree(GetProcessHeap(), 0, xml_utf8);
        return ERROR_BAD_PROFILE;
    }

    uint32_t total = (uint32_t)sizeof(BsWlanProfileReq) + xml_len;
    BYTE *req_buf = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total);
    if (!req_buf) {
        HeapFree(GetProcessHeap(), 0, xml_utf8);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    BsWlanProfileReq *preq = (BsWlanProfileReq *)req_buf;
    translate_win_to_unix_guid(pInterfaceGuid, preq->guid);
    preq->xml_len = xml_len;
    preq->flags = (dwFlags << 1) | (bOverwrite ? 1u : 0u);
    memcpy(req_buf + sizeof(BsWlanProfileReq), xml_utf8, xml_len);
    HeapFree(GetProcessHeap(), 0, xml_utf8);

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)req_buf;
    params.in_len = total;

    DWORD err = call_unix(WLAN_UNIX_SET_PROFILE, &params);
    if (pdwReasonCode) *pdwReasonCode = params.reason_code;
    HeapFree(GetProcessHeap(), 0, req_buf);
    return err;
}

DWORD WINAPI WlanGetProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                            LPCWSTR strProfileName, PVOID pReserved,
                            LPWSTR *pstrProfileXml, DWORD *pdwFlags,
                            DWORD *pdwGrantedAccess) {
    if (pReserved != NULL || !pInterfaceGuid || !strProfileName || !pstrProfileXml) {
        return ERROR_INVALID_PARAMETER;
    }
    *pstrProfileXml = NULL;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    uint32_t name_len = 0;
    char *name_utf8 = wide_to_utf8_alloc(strProfileName, &name_len);
    if (!name_utf8) return ERROR_INVALID_PARAMETER;

    BsWlanProfileReq preq;
    memset(&preq, 0, sizeof(preq));
    translate_win_to_unix_guid(pInterfaceGuid, preq.guid);
    snprintf(preq.profile_name, sizeof(preq.profile_name), "%s", name_utf8);
    if (pdwFlags) preq.flags = *pdwFlags;
    HeapFree(GetProcessHeap(), 0, name_utf8);

    const uint32_t xml_cap = 65536u;
    char *xml_out = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, xml_cap);
    if (!xml_out) return ERROR_NOT_ENOUGH_MEMORY;

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)&preq;
    params.in_len = (uint32_t)sizeof(preq);
    params.out_ptr = (uint64_t)(uintptr_t)xml_out;
    params.out_cap = xml_cap;

    DWORD err = call_unix(WLAN_UNIX_GET_PROFILE, &params);
    if (err != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, xml_out);
        return err;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, xml_out, -1, NULL, 0);
    if (wlen <= 0) {
        HeapFree(GetProcessHeap(), 0, xml_out);
        return ERROR_GEN_FAILURE;
    }
    LPWSTR wxml = (LPWSTR)wlan_alloc_zero((SIZE_T)wlen * sizeof(WCHAR));
    if (!wxml) {
        HeapFree(GetProcessHeap(), 0, xml_out);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    MultiByteToWideChar(CP_UTF8, 0, xml_out, -1, wxml, wlen);
    HeapFree(GetProcessHeap(), 0, xml_out);

    if (pdwFlags) *pdwFlags = params.extra0;
    if (pdwGrantedAccess) *pdwGrantedAccess = params.extra1;
    *pstrProfileXml = wxml;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanGetProfileList(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                                PVOID pReserved, PWLAN_PROFILE_INFO_LIST *ppProfileList) {
    if (pReserved != NULL || !pInterfaceGuid || !ppProfileList) {
        return ERROR_INVALID_PARAMETER;
    }
    *ppProfileList = NULL;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanProfileListResp *wire = (BsWlanProfileListResp *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(BsWlanProfileListResp));
    if (!wire) return ERROR_NOT_ENOUGH_MEMORY;

    uint8_t unix_guid[16];
    translate_win_to_unix_guid(pInterfaceGuid, unix_guid);
    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)unix_guid;
    params.in_len = (uint32_t)sizeof(unix_guid);
    params.out_ptr = (uint64_t)(uintptr_t)wire;
    params.out_cap = (uint32_t)sizeof(*wire);

    DWORD err = call_unix(WLAN_UNIX_GET_PROFILE_LIST, &params);
    if (err != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, wire);
        return err;
    }

    DWORD count = wire->count;
    if (count > BS_MAX_WLAN_PROFILES) count = BS_MAX_WLAN_PROFILES;
    /* offsetof, not sizeof: headers declare the trailing array as [] or [1]. */
    SIZE_T list_bytes = offsetof(WLAN_PROFILE_INFO_LIST, ProfileInfo) + (SIZE_T)count * sizeof(WLAN_PROFILE_INFO);
    PWLAN_PROFILE_INFO_LIST list = (PWLAN_PROFILE_INFO_LIST)wlan_alloc_zero(list_bytes);
    if (!list) {
        HeapFree(GetProcessHeap(), 0, wire);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    list->dwNumberOfItems = count;
    list->dwIndex = 0;
    for (DWORD i = 0; i < count; ++i) {
        utf8_to_wide_fixed(wire->profiles[i].profile_name,
                           list->ProfileInfo[i].strProfileName, WLAN_MAX_NAME_LENGTH);
        list->ProfileInfo[i].dwFlags = wire->profiles[i].flags;
    }

    HeapFree(GetProcessHeap(), 0, wire);
    *ppProfileList = list;
    return ERROR_SUCCESS;
}

DWORD WINAPI WlanDeleteProfile(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                               LPCWSTR strProfileName, PVOID pReserved) {
    if (pReserved != NULL || !pInterfaceGuid || !strProfileName) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    char *name_utf8 = wide_to_utf8_alloc(strProfileName, NULL);
    if (!name_utf8) return ERROR_INVALID_PARAMETER;

    BsWlanProfileReq preq;
    memset(&preq, 0, sizeof(preq));
    translate_win_to_unix_guid(pInterfaceGuid, preq.guid);
    snprintf(preq.profile_name, sizeof(preq.profile_name), "%s", name_utf8);
    HeapFree(GetProcessHeap(), 0, name_utf8);

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)&preq;
    params.in_len = (uint32_t)sizeof(preq);

    return call_unix(WLAN_UNIX_DELETE_PROFILE, &params);
}

DWORD WINAPI WlanConnect(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                         const PWLAN_CONNECTION_PARAMETERS pConnectionParameters,
                         PVOID pReserved) {
    if (pReserved != NULL || !pInterfaceGuid || !pConnectionParameters) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    BsWlanConnectReq creq;
    memset(&creq, 0, sizeof(creq));
    translate_win_to_unix_guid(pInterfaceGuid, creq.guid);
    creq.mode = (uint32_t)pConnectionParameters->wlanConnectionMode;

    if (pConnectionParameters->strProfile) {
        char *pname = wide_to_utf8_alloc(pConnectionParameters->strProfile, NULL);
        if (pname) {
            snprintf(creq.profile_name, sizeof(creq.profile_name), "%s", pname);
            HeapFree(GetProcessHeap(), 0, pname);
        }
    }
    if (pConnectionParameters->pDot11Ssid &&
        pConnectionParameters->pDot11Ssid->uSSIDLength > 0) {
        uint32_t n = pConnectionParameters->pDot11Ssid->uSSIDLength;
        if (n > DOT11_SSID_MAX_LENGTH) n = DOT11_SSID_MAX_LENGTH;
        memcpy(creq.ssid, pConnectionParameters->pDot11Ssid->ucSSID, n);
        creq.ssid_len = n;
    }

    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)&creq;
    params.in_len = (uint32_t)sizeof(creq);

    DWORD err = call_unix(WLAN_UNIX_CONNECT, &params);

    WLAN_CONNECTION_NOTIFICATION_DATA cnd;
    memset(&cnd, 0, sizeof(cnd));
    cnd.wlanConnectionMode = pConnectionParameters->wlanConnectionMode;
    if (pConnectionParameters->strProfile) {
        wcsncpy(cnd.strProfileName, pConnectionParameters->strProfile,
                WLAN_MAX_NAME_LENGTH - 1);
    }
    if (pConnectionParameters->pDot11Ssid) {
        cnd.dot11Ssid = *pConnectionParameters->pDot11Ssid;
    }
    cnd.dot11BssType = pConnectionParameters->dot11BssType;
    cnd.wlanReasonCode = params.reason_code;

    if (err == ERROR_SUCCESS) {
        emit_notification_all(pInterfaceGuid, WLAN_NOTIFICATION_SOURCE_ACM,
                              wlan_notification_acm_connection_complete,
                              &cnd, sizeof(cnd));
    } else if (params.reason_code != 0) {
        emit_notification_all(pInterfaceGuid, WLAN_NOTIFICATION_SOURCE_ACM,
                              wlan_notification_acm_connection_attempt_fail,
                              &cnd, sizeof(cnd));
    }
    return err;
}

DWORD WINAPI WlanDisconnect(HANDLE hClientHandle, const GUID *pInterfaceGuid,
                            PVOID pReserved) {
    if (pReserved != NULL || !pInterfaceGuid) return ERROR_INVALID_PARAMETER;
    if (!validate_client(hClientHandle)) return ERROR_INVALID_HANDLE;

    uint8_t unix_guid[16];
    translate_win_to_unix_guid(pInterfaceGuid, unix_guid);
    WlanUnixParams params;
    memset(&params, 0, sizeof(params));
    params.in_ptr = (uint64_t)(uintptr_t)unix_guid;
    params.in_len = (uint32_t)sizeof(unix_guid);

    DWORD err = call_unix(WLAN_UNIX_DISCONNECT, &params);
    if (err == ERROR_SUCCESS) {
        WLAN_CONNECTION_NOTIFICATION_DATA cnd;
        memset(&cnd, 0, sizeof(cnd));
        cnd.wlanConnectionMode = wlan_connection_mode_profile;
        cnd.dot11BssType = dot11_BSS_type_infrastructure;
        cnd.wlanReasonCode = params.reason_code ? params.reason_code : 0x38001u;
        emit_notification_all(pInterfaceGuid, WLAN_NOTIFICATION_SOURCE_ACM,
                              wlan_notification_acm_disconnected,
                              &cnd, sizeof(cnd));
    }
    return err;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)hinst;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        if (!g_cs_init) {
            InitializeCriticalSection(&g_clients_cs);
            memset(g_guid_map, 0, sizeof(g_guid_map));
            g_cs_init = TRUE;
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_cs_init && reserved == NULL) {
            HANDLE threads[MAX_WLAN_CLIENTS];
            DWORD tids[MAX_WLAN_CLIENTS];
            HANDLE events[MAX_WLAN_CLIENTS];
            int n = 0;

            EnterCriticalSection(&g_clients_cs);
            for (int i = 0; i < MAX_WLAN_CLIENTS; ++i) {
                if (!g_clients[i].in_use) continue;
                g_clients[i].closing = TRUE;
                g_clients[i].callback = NULL;
                g_clients[i].notif_source = 0;
                flush_and_stop_client_locked(&g_clients[i], &threads[n], &tids[n], &events[n]);
                g_clients[i].in_use = FALSE;
                g_clients[i].closing = FALSE;
                n++;
            }
            memset(g_guid_map, 0, sizeof(g_guid_map));
            LeaveCriticalSection(&g_clients_cs);

            for (int i = 0; i < n; ++i) {
                if (threads[i]) {
                    if (tids[i] != GetCurrentThreadId()) {
                        WaitForSingleObject(threads[i], 5000);
                    }
                    CloseHandle(threads[i]);
                }
                if (events[i]) CloseHandle(events[i]);
            }

            DeleteCriticalSection(&g_clients_cs);
            g_cs_init = FALSE;
        }
    }
    return TRUE;
}
