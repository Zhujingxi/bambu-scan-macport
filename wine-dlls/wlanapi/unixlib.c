#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"
#include "bs_wlan_wire.h"
#include "unixlib.h"

/* STATUS_SUCCESS / STATUS_INVALID_PARAMETER in NTSTATUS */
#define BS_NT_STATUS_SUCCESS           0x00000000u
#define BS_NT_STATUS_INVALID_PARAMETER 0xC000000Du

/* Win32 error fallbacks when the CoreWLAN daemon is unavailable */
#define BS_WIN32_SERVICE_NOT_ACTIVE    1062u
#define BS_WIN32_INSUFFICIENT_BUFFER   122u
#define BS_WIN32_GEN_FAILURE           31u
#define BS_WIN32_NOT_FOUND             1168u

static BsIpcClient g_ipc = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .fd = -1,
    .next_req_id = 0
};

static int wlan_ipc_roundtrip(uint32_t cmd,
                              const void *req, uint32_t req_len,
                              uint32_t *out_status,
                              void **out_resp, uint32_t *out_resp_len) {
    return bs_ipc_call_with_preferred_env(&g_ipc, "BAMBUSCAN_WLAN_SOCK",
                                          cmd, req, req_len,
                                          out_status, out_resp, out_resp_len, NULL);
}

static uint32_t bs_status_to_win32(uint32_t status) {
    switch (status) {
        case BS_OK:
            return 0u;
        case BS_ERR_INVALID_ARGUMENT:
            return 87u;   /* ERROR_INVALID_PARAMETER */
        case BS_ERR_OUT_OF_MEMORY:
            return 8u;    /* ERROR_NOT_ENOUGH_MEMORY */
        case BS_ERR_NOT_FOUND:
            return BS_WIN32_NOT_FOUND;
        case BS_ERR_NOT_SUPPORTED:
            return 50u;   /* ERROR_NOT_SUPPORTED */
        default:
            return BS_WIN32_GEN_FAILURE;
    }
}

static uint32_t wlan_call_raw(uint32_t cmd, void *args) {
    if (!args) return BS_NT_STATUS_INVALID_PARAMETER;
    WlanUnixParams *p = (WlanUnixParams *)args;
    const void *in_buf = (const void *)(uintptr_t)p->in_ptr;
    void *out_buf = (void *)(uintptr_t)p->out_ptr;

    p->bs_status = BS_ERR_IO;
    p->win32_error = BS_WIN32_SERVICE_NOT_ACTIVE;
    p->reason_code = 0;
    p->out_len = 0;

    uint32_t status = BS_ERR_IO;
    void *resp = NULL;
    uint32_t resp_len = 0;

    if (wlan_ipc_roundtrip(cmd, in_buf, p->in_len, &status, &resp, &resp_len) != 0) {
        free(resp);
        return BS_NT_STATUS_SUCCESS;
    }

    p->bs_status = status;
    p->win32_error = bs_status_to_win32(status);

    if (resp && resp_len > 0) {
        if (out_buf && p->out_cap > 0) {
            if (resp_len > p->out_cap) {
                p->out_len = resp_len;
                p->win32_error = BS_WIN32_INSUFFICIENT_BUFFER;
            } else {
                memcpy(out_buf, resp, resp_len);
                p->out_len = resp_len;
            }
        }
    }
    free(resp);
    return BS_NT_STATUS_SUCCESS;
}

static uint32_t wlan_call_op(uint32_t cmd, void *args) {
    if (!args) return BS_NT_STATUS_INVALID_PARAMETER;
    WlanUnixParams *p = (WlanUnixParams *)args;
    const void *in_buf = (const void *)(uintptr_t)p->in_ptr;

    p->bs_status = BS_ERR_IO;
    p->win32_error = BS_WIN32_SERVICE_NOT_ACTIVE;
    p->reason_code = 0;
    p->out_len = 0;

    uint32_t status = BS_ERR_IO;
    void *resp = NULL;
    uint32_t resp_len = 0;

    if (wlan_ipc_roundtrip(cmd, in_buf, p->in_len, &status, &resp, &resp_len) != 0) {
        free(resp);
        return BS_NT_STATUS_SUCCESS;
    }

    p->bs_status = status;
    if (resp && resp_len >= sizeof(BsWlanOpResp)) {
        const BsWlanOpResp *op = (const BsWlanOpResp *)resp;
        p->win32_error = op->win32_error;
        p->reason_code = op->reason_code;
    } else {
        p->win32_error = bs_status_to_win32(status);
    }
    free(resp);
    return BS_NT_STATUS_SUCCESS;
}

static uint32_t unix_enum_interfaces(void *args) {
    return wlan_call_raw(BS_CMD_WLAN_ENUM_INTERFACES, args);
}

static uint32_t unix_query_interface(void *args) {
    return wlan_call_raw(BS_CMD_WLAN_QUERY_INTERFACE, args);
}

static uint32_t unix_scan(void *args) {
    return wlan_call_op(BS_CMD_WLAN_SCAN, args);
}

static uint32_t unix_get_networks(void *args) {
    return wlan_call_raw(BS_CMD_WLAN_GET_NETWORKS, args);
}

static uint32_t unix_set_profile(void *args) {
    return wlan_call_op(BS_CMD_WLAN_SET_PROFILE, args);
}

static uint32_t unix_get_profile(void *args) {
    if (!args) return BS_NT_STATUS_INVALID_PARAMETER;
    WlanUnixParams *p = (WlanUnixParams *)args;
    const void *in_buf = (const void *)(uintptr_t)p->in_ptr;
    void *out_buf = (void *)(uintptr_t)p->out_ptr;

    p->bs_status = BS_ERR_IO;
    p->win32_error = BS_WIN32_SERVICE_NOT_ACTIVE;
    p->reason_code = 0;
    p->extra0 = 0;
    p->extra1 = 0;
    p->out_len = 0;

    uint32_t status = BS_ERR_IO;
    void *resp = NULL;
    uint32_t resp_len = 0;

    if (wlan_ipc_roundtrip(BS_CMD_WLAN_GET_PROFILE, in_buf, p->in_len,
                           &status, &resp, &resp_len) != 0) {
        free(resp);
        return BS_NT_STATUS_SUCCESS;
    }

    p->bs_status = status;
    if (status != BS_OK || !resp || resp_len < sizeof(BsWlanProfileDataResp)) {
        p->win32_error = bs_status_to_win32(status);
        free(resp);
        return BS_NT_STATUS_SUCCESS;
    }

    const BsWlanProfileDataResp *pr = (const BsWlanProfileDataResp *)resp;
    p->win32_error = pr->win32_error;
    p->extra0 = pr->flags;
    p->extra1 = pr->granted_access;

    if (pr->xml_len > 0 && sizeof(BsWlanProfileDataResp) + pr->xml_len <= resp_len) {
        const char *xml = (const char *)resp + sizeof(BsWlanProfileDataResp);
        p->out_len = pr->xml_len;
        if (out_buf && pr->xml_len <= p->out_cap) {
            memcpy(out_buf, xml, pr->xml_len);
        } else {
            p->win32_error = BS_WIN32_INSUFFICIENT_BUFFER;
        }
    }
    free(resp);
    return BS_NT_STATUS_SUCCESS;
}

static uint32_t unix_get_profile_list(void *args) {
    return wlan_call_raw(BS_CMD_WLAN_GET_PROFILE_LIST, args);
}

static uint32_t unix_delete_profile(void *args) {
    return wlan_call_op(BS_CMD_WLAN_DELETE_PROFILE, args);
}

static uint32_t unix_connect(void *args) {
    return wlan_call_op(BS_CMD_WLAN_CONNECT, args);
}

static uint32_t unix_disconnect(void *args) {
    return wlan_call_op(BS_CMD_WLAN_DISCONNECT, args);
}

typedef uint32_t (*unixlib_entry_t)(void *args);

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_funcs[WLAN_UNIX_FUNC_COUNT] = {
    unix_enum_interfaces,
    unix_query_interface,
    unix_scan,
    unix_get_networks,
    unix_set_profile,
    unix_get_profile,
    unix_get_profile_list,
    unix_delete_profile,
    unix_connect,
    unix_disconnect,
};

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_wow64_funcs[WLAN_UNIX_FUNC_COUNT] = {
    unix_enum_interfaces,
    unix_query_interface,
    unix_scan,
    unix_get_networks,
    unix_set_profile,
    unix_get_profile,
    unix_get_profile_list,
    unix_delete_profile,
    unix_connect,
    unix_disconnect,
};
