#ifndef BAMBUSCAN_WLAN_WIRE_H
#define BAMBUSCAN_WLAN_WIRE_H

#include "bambuscan_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct __attribute__((aligned(8))) BsWlanOpResp {
    uint32_t win32_error;
    uint32_t reason_code;
} BsWlanOpResp;

typedef struct __attribute__((aligned(8))) BsWlanProfileDataResp {
    uint32_t win32_error;
    uint32_t flags;
    uint32_t granted_access;
    uint32_t xml_len; /* byte length including trailing NUL */
    /* Followed by char xml[xml_len] (UTF-8, NUL-terminated) */
} BsWlanProfileDataResp;

typedef struct __attribute__((aligned(8))) BsWlanProfileEntryWire {
    char     profile_name[256];
    uint32_t flags;
    uint32_t reserved;
} BsWlanProfileEntryWire;

typedef struct __attribute__((aligned(8))) BsWlanProfileListResp {
    uint32_t count;
    uint32_t reserved;
    BsWlanProfileEntryWire profiles[BS_MAX_WLAN_PROFILES];
} BsWlanProfileListResp;

#ifdef __cplusplus
}
#endif

#endif /* BAMBUSCAN_WLAN_WIRE_H */
