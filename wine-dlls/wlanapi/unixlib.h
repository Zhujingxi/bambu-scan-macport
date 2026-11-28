#ifndef BAMBUSCAN_WLAN_UNIXLIB_H
#define BAMBUSCAN_WLAN_UNIXLIB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Ensure fixed-width ABI compatibility between PE64 (LLP64) and macOS x86_64 (LP64).
 * Never put `long`, `BOOL`, or native pointers of differing widths in these structs. */

enum WlanUnixFunc {
    WLAN_UNIX_ENUM_INTERFACES  = 0,
    WLAN_UNIX_QUERY_INTERFACE  = 1,
    WLAN_UNIX_SCAN             = 2,
    WLAN_UNIX_GET_NETWORKS     = 3,
    WLAN_UNIX_SET_PROFILE      = 4,
    WLAN_UNIX_GET_PROFILE      = 5,
    WLAN_UNIX_GET_PROFILE_LIST = 6,
    WLAN_UNIX_DELETE_PROFILE   = 7,
    WLAN_UNIX_CONNECT          = 8,
    WLAN_UNIX_DISCONNECT       = 9,
    WLAN_UNIX_FUNC_COUNT       = 10
};

typedef struct __attribute__((aligned(8))) WlanUnixParams {
    uint32_t bs_status;      /* out: enum BsErrorCode */
    uint32_t win32_error;    /* out: Win32 error code (ERROR_SUCCESS=0) */
    uint32_t reason_code;    /* out: WLAN_REASON_CODE */
    uint32_t extra0;         /* out: e.g. profile flags */
    uint32_t extra1;         /* out: e.g. granted_access */
    uint32_t in_len;         /* in: request payload byte length */
    uint32_t out_cap;        /* in: out_ptr capacity in bytes */
    uint32_t out_len;        /* out: bytes copied into out_ptr */
    uint64_t in_ptr;         /* in: pointer to request payload in shared VA */
    uint64_t out_ptr;        /* in: pointer to output buffer in shared VA */
} WlanUnixParams;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(WlanUnixParams) == 48, "WlanUnixParams ABI mismatch");
#endif

#ifdef __cplusplus
}
#endif

#endif /* BAMBUSCAN_WLAN_UNIXLIB_H */
