#ifndef BAMBUSCAN_PROTOCOL_H
#define BAMBUSCAN_PROTOCOL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BAMBUSCAN_PROTOCOL_MAGIC   0x42534331u /* "BSC1" */
#define BAMBUSCAN_PROTOCOL_VERSION 1u
#define BAMBUSCAN_PAGE_SIZE        16384ull    /* LCM of Apple Silicon 16KB and Rosetta 4KB */

/* Generic pointer tag bits [63:56] for PTX cvta / isspacep / generic ld/st */
#define BS_PTR_TAG_SHIFT   56u
#define BS_PTR_TAG_MASK    0xFF00000000000000ull
#define BS_PTR_TAG_GLOBAL  0x00ull
#define BS_PTR_TAG_SHARED  0x01ull
#define BS_PTR_TAG_LOCAL   0x02ull
#define BS_PTR_TAG_CONST   0x03ull
#define BS_PTR_TAG_PARAM   0x04ull

enum BsCommandType {
    BS_CMD_INIT                  = 1,
    BS_CMD_PING                  = 2,
    BS_CMD_CLIENT_RESET          = 3,
    BS_CMD_SHM_ALLOC             = 10,
    BS_CMD_SHM_FREE              = 11,
    BS_CMD_REGISTER_MODULE       = 20,
    BS_CMD_UNREGISTER_MODULE     = 21,
    BS_CMD_MEMCPY_TO_SYMBOL      = 22,
    BS_CMD_PRECOMPILE_MODULE      = 23,
    BS_CMD_FINISH_PRECOMPILE      = 24,
    BS_CMD_STREAM_CREATE         = 30,
    BS_CMD_STREAM_DESTROY        = 31,
    BS_CMD_STREAM_SYNC           = 32,
    BS_CMD_DEVICE_SYNC           = 33,
    BS_CMD_EVENT_CREATE          = 40,
    BS_CMD_EVENT_DESTROY         = 41,
    BS_CMD_EVENT_RECORD          = 42,
    BS_CMD_EVENT_SYNC            = 43,
    BS_CMD_EVENT_ELAPSED         = 44,
    BS_CMD_EVENT_QUERY           = 45,
    BS_CMD_STREAM_WAIT_EVENT     = 46,
    BS_CMD_LAUNCH_BATCH          = 50,
    BS_CMD_FUNC_GET_ATTRS        = 51,
    BS_CMD_SURFACE_CREATE        = 60,
    BS_CMD_SURFACE_DESTROY       = 61,
    BS_CMD_ARRAY_ALLOC           = 62,
    BS_CMD_ARRAY_FREE            = 63,
    BS_CMD_ARRAY_UPLOAD          = 64,
    /* Super Resolution (rc_super_resolution.dll) */
    BS_CMD_SR_INIT               = 70,
    BS_CMD_SR_PROCESS            = 71,
    BS_CMD_SR_DESTROY            = 72,
    /* CoreWLAN (wlanapi.dll) */
    BS_CMD_WLAN_ENUM_INTERFACES  = 80,
    BS_CMD_WLAN_QUERY_INTERFACE  = 81,
    BS_CMD_WLAN_SCAN             = 82,
    BS_CMD_WLAN_GET_NETWORKS     = 83,
    BS_CMD_WLAN_SET_PROFILE      = 84,
    BS_CMD_WLAN_GET_PROFILE      = 85,
    BS_CMD_WLAN_GET_PROFILE_LIST = 86,
    BS_CMD_WLAN_DELETE_PROFILE   = 87,
    BS_CMD_WLAN_CONNECT          = 88,
    BS_CMD_WLAN_DISCONNECT       = 89
};

enum BsBatchOpKind {
    BS_BATCH_OP_LAUNCH = 1,
    BS_BATCH_OP_MEMSET = 2,
    BS_BATCH_OP_MEMCPY = 3
};

enum BsErrorCode {
    BS_OK                    = 0,
    BS_ERR_INVALID_ARGUMENT  = 1,
    BS_ERR_OUT_OF_MEMORY     = 2,
    BS_ERR_NOT_FOUND         = 3,
    BS_ERR_COMPILE_FAILED    = 4,
    BS_ERR_METAL_ERROR       = 5,
    BS_ERR_NOT_SUPPORTED     = 6,
    BS_ERR_UNSUPPORTED_PTX   = 7,
    BS_ERR_IO                = 8,
    BS_ERR_WLAN_ERROR        = 9
};

/* Surface / texture descriptor shared across host & MSL (fixed 64 bytes) */
typedef struct __attribute__((aligned(8))) BsSurfaceDesc {
    uint64_t gpu_va;        /* Unified memory base address of pixel/texel buffer */
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t pitch_bytes;
    uint32_t element_bytes; /* 1, 2, 4, 8, 16 */
    uint32_t channels;      /* 1, 2, 4 */
    uint32_t format_kind;   /* 0=u8, 1=u16, 2=f32, 3=i32, 4=u32, 5=f16 */
    uint32_t filter_mode;   /* 0=point, 1=linear */
    uint32_t address_mode;  /* 0=clamp, 1=wrap, 2=border, 3=mirror */
    uint32_t normalized;    /* 0=unnormalized, 1=normalized */
    uint32_t dim;           /* 1=1D, 2=2D, 3=3D */
    uint32_t reserved;
} BsSurfaceDesc;

/* Standard wire header preceding every AF_UNIX request/response */
typedef struct __attribute__((aligned(8))) BsMsgHeader {
    uint32_t magic;         /* BAMBUSCAN_PROTOCOL_MAGIC */
    uint32_t version;       /* BAMBUSCAN_PROTOCOL_VERSION */
    uint32_t cmd;           /* enum BsCommandType */
    uint32_t status;        /* enum BsErrorCode (in response) */
    uint64_t request_id;
    uint32_t payload_size;  /* bytes immediately following header */
    uint32_t flags;
} BsMsgHeader;

typedef struct __attribute__((aligned(8))) BsInitResp {
    uint64_t total_unified_mem_bytes;
    uint64_t free_unified_mem_bytes;
    uint32_t max_threadgroup_mem_bytes;
    uint32_t max_threads_per_threadgroup;
    uint32_t simd_width;
    uint32_t supports_metal3;
    char     device_name[128];
    uint32_t gpu_core_count;
    uint32_t reserved;
} BsInitResp;

typedef struct __attribute__((aligned(8))) BsShmAllocReq {
    uint64_t size_bytes;
    uint32_t slab_hint;     /* 1 = slab arena, 0 = dedicated */
    uint32_t flags;
} BsShmAllocReq;

typedef struct __attribute__((aligned(8))) BsShmAllocResp {
    uint64_t slab_id;
    uint64_t gpu_va;        /* MTLBuffer.gpuAddress (pass-through UVA) */
    uint64_t size_bytes;    /* 16KB-aligned actual size */
    /* 1 fd attached via SCM_RIGHTS on success */
} BsShmAllocResp;

typedef struct __attribute__((aligned(8))) BsShmFreeReq {
    uint64_t slab_id;
} BsShmFreeReq;

typedef struct __attribute__((aligned(8))) BsClientResetReq {
    uint32_t reset_modules; /* 0 = cudaDeviceReset (keep registered modules), 1 = full shutdown */
    uint32_t reserved;
} BsClientResetReq;

typedef struct __attribute__((aligned(8))) BsRegisterModuleReq {
    uint64_t module_id;
    uint32_t ptx_count;
    uint32_t reserved;
    /* Followed by ptx_count entries of:
       uint32_t sm_arch;
       uint32_t ptx_len; (including or excluding NUL, NUL-terminated)
       uint8_t  ptx_bytes[ptx_len]; (padded to 8-byte boundary)
    */
} BsRegisterModuleReq;

typedef struct __attribute__((aligned(8))) BsRegisterModuleResp {
    uint64_t const_gpu_va;
    uint64_t const_size_bytes;
    uint32_t kernel_count;
    uint32_t compiled_ok;
    /* Followed by kernel_count entries of BsKernelInfoHeader + name */
} BsRegisterModuleResp;

typedef struct __attribute__((aligned(8))) BsKernelInfo {
    uint64_t kernel_handle;
    uint32_t param_total_bytes;
    uint32_t static_shared_bytes;
    uint32_t max_threads_per_block;
    uint32_t num_regs;
    uint32_t name_len;
    uint32_t compile_ok;
    /* Followed by char name[name_len] (NUL-terminated, 8-byte aligned) */
} BsKernelInfo;

typedef struct __attribute__((aligned(8))) BsMemcpyToSymbolReq {
    uint64_t module_id;
    uint64_t offset;
    uint64_t size_bytes;
    uint32_t name_len;
    uint32_t reserved;
    /* Followed by char symbol_name[name_len] (aligned 8) + uint8_t data[size_bytes] */
} BsMemcpyToSymbolReq;

typedef struct __attribute__((aligned(8))) BsStreamCreateResp {
    uint64_t stream_id;
} BsStreamCreateResp;

typedef struct __attribute__((aligned(8))) BsStreamOpReq {
    uint64_t stream_id;
} BsStreamOpReq;

typedef struct __attribute__((aligned(8))) BsEventCreateReq {
    uint32_t flags;
    uint32_t reserved;
} BsEventCreateReq;

typedef struct __attribute__((aligned(8))) BsEventCreateResp {
    uint64_t event_id;
} BsEventCreateResp;

typedef struct __attribute__((aligned(8))) BsEventRecordReq {
    uint64_t event_id;
    uint64_t stream_id;
} BsEventRecordReq;

typedef struct __attribute__((aligned(8))) BsEventOpReq {
    uint64_t event_id;
} BsEventOpReq;

typedef struct __attribute__((aligned(8))) BsEventElapsedReq {
    uint64_t start_event_id;
    uint64_t end_event_id;
} BsEventElapsedReq;

typedef struct __attribute__((aligned(8))) BsEventElapsedResp {
    float    elapsed_ms;
    uint32_t reserved;
} BsEventElapsedResp;

typedef struct __attribute__((aligned(8))) BsStreamWaitEventReq {
    uint64_t stream_id;
    uint64_t event_id;
    uint32_t flags;
    uint32_t reserved;
} BsStreamWaitEventReq;

typedef struct __attribute__((aligned(8))) BsBatchHeader {
    uint64_t stream_id;
    uint32_t op_count;
    uint32_t sync_after; /* 1 = block until GPU finishes batch */
    /* Followed by op_count variable-length op records, 8-byte aligned */
} BsBatchHeader;

typedef struct __attribute__((aligned(8))) BsBatchLaunchOp {
    uint32_t kind; /* BS_BATCH_OP_LAUNCH */
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t grid_z;
    uint32_t block_x;
    uint32_t block_y;
    uint32_t block_z;
    uint32_t shared_mem_bytes;
    uint64_t kernel_handle;
    uint32_t param_bytes_len;
    uint32_t arg_count;
    /* Followed by param_bytes_len bytes (aligned 8) */
} BsBatchLaunchOp;

typedef struct __attribute__((aligned(8))) BsBatchMemsetOp {
    uint32_t kind; /* BS_BATCH_OP_MEMSET */
    uint32_t value;
    uint64_t dst_gpu_va;
    uint64_t count_bytes;
} BsBatchMemsetOp;

typedef struct __attribute__((aligned(8))) BsBatchMemcpyOp {
    uint32_t kind; /* BS_BATCH_OP_MEMCPY */
    uint32_t reserved;
    uint64_t dst_gpu_va;
    uint64_t src_gpu_va;
    uint64_t count_bytes;
} BsBatchMemcpyOp;

typedef struct __attribute__((aligned(8))) BsFuncAttrsReq {
    uint64_t kernel_handle;
} BsFuncAttrsReq;

typedef struct __attribute__((aligned(8))) BsFuncAttrsResp {
    uint32_t max_threads_per_block;
    uint32_t shared_size_bytes;
    uint32_t const_size_bytes;
    uint32_t local_size_bytes;
    uint32_t num_regs;
    uint32_t ptx_version;
    uint32_t binary_version;
    uint32_t reserved;
} BsFuncAttrsResp;

/* Super Resolution */
enum BsSrModelKind {
    BS_SR_MODEL_NAFNET  = 1,
    BS_SR_MODEL_RESRGAN = 2
};

typedef struct __attribute__((aligned(8))) BsSrInitReq {
    uint64_t instance_id;
    uint32_t model_kind; /* enum BsSrModelKind */
    uint32_t path_len;
    /* Followed by char model_path[path_len] */
} BsSrInitReq;

typedef struct __attribute__((aligned(8))) BsSrProcessReq {
    uint64_t instance_id;
    uint32_t model_kind;
    uint32_t width;
    uint32_t height;
    uint32_t channels;    /* 3 (BGR/RGB) or 4 */
    uint32_t scale_factor;/* 1 for NAFNet, 2/4 for ResrGan */
    uint32_t src_bytes;
    uint32_t dst_bytes;
    uint32_t mode;        /* 0 = auto (metal), 1 = metal, 2 = fallback */
    /* Followed by uint8_t src_pixels[src_bytes] (or SHM) */
} BsSrProcessReq;

typedef struct __attribute__((aligned(8))) BsSrProcessResp {
    uint32_t out_width;
    uint32_t out_height;
    uint32_t dst_bytes;
    uint32_t used_metal;
    /* Followed by uint8_t dst_pixels[dst_bytes] */
} BsSrProcessResp;

/* CoreWLAN */
#define BS_MAX_WLAN_IFACES   8u
#define BS_MAX_WLAN_NETWORKS 128u
#define BS_MAX_WLAN_PROFILES 64u

typedef struct __attribute__((aligned(8))) BsWlanInterfaceWire {
    uint8_t  guid[16];
    uint32_t state;        /* WLAN_INTERFACE_STATE (1=connected, 4=disconnected) */
    uint32_t channel;
    char     bsd_name[32];
    char     description[128];
    char     current_ssid[64];
    uint8_t  bssid[6];
    uint8_t  pad[2];
    uint32_t signal_quality; /* 0..100 */
    uint32_t phy_type;
    uint32_t rx_rate_kbps;
    uint32_t tx_rate_kbps;
    uint32_t security_enabled;
    uint32_t auth_algo;
    uint32_t cipher_algo;
    uint32_t location_authorized; /* 1 if CoreLocation authorized or SSID unredacted */
    uint8_t  hw_mac[6];           /* Interface hardware MAC address for iphlpapi matching */
    uint8_t  hw_mac_valid;        /* 1 if hw_mac is populated */
    uint8_t  hw_mac_pad;
} BsWlanInterfaceWire;

typedef struct __attribute__((aligned(8))) BsWlanEnumResp {
    uint32_t count;
    uint32_t reserved;
    BsWlanInterfaceWire ifaces[BS_MAX_WLAN_IFACES];
} BsWlanEnumResp;

typedef struct __attribute__((aligned(8))) BsWlanNetworkWire {
    char     ssid[64];
    uint32_t ssid_len;
    uint32_t bss_type;     /* 1 = infrastructure, 2 = independent */
    uint32_t signal_quality;
    int32_t  rssi_dbm;
    uint32_t security_enabled;
    uint32_t auth_algo;    /* 1=open, 7=RSNA_PSK, etc. */
    uint32_t cipher_algo;  /* 0=none, 4=CCMP */
    uint32_t connectable;
    uint32_t channel;
    uint32_t flags;        /* 1 = currently connected, 2 = profile exists */
    char     profile_name[128];
} BsWlanNetworkWire;

typedef struct __attribute__((aligned(8))) BsWlanScanReq {
    uint8_t  guid[16];
    char     ssid[64];
    uint32_t ssid_len;
    uint32_t reserved;
} BsWlanScanReq;

typedef struct __attribute__((aligned(8))) BsWlanNetworksResp {
    uint32_t count;
    uint32_t reserved;
    BsWlanNetworkWire networks[BS_MAX_WLAN_NETWORKS];
} BsWlanNetworksResp;

typedef struct __attribute__((aligned(8))) BsWlanProfileReq {
    uint8_t  guid[16];
    char     profile_name[128];
    uint32_t xml_len;
    uint32_t flags;
    /* Followed by char xml[xml_len] for SetProfile */
} BsWlanProfileReq;

typedef struct __attribute__((aligned(8))) BsWlanConnectReq {
    uint8_t  guid[16];
    char     profile_name[128];
    char     ssid[64];
    uint32_t ssid_len;
    uint32_t mode;
} BsWlanConnectReq;

#ifdef __cplusplus
}
#endif

#endif /* BAMBUSCAN_PROTOCOL_H */
