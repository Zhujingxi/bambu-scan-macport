#ifndef RC_SUPER_RESOLUTION_UNIX_H
#define RC_SUPER_RESOLUTION_UNIX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum SrUnixCallCode {
    SR_UNIX_ATTACH  = 0,
    SR_UNIX_INIT    = 1,
    SR_UNIX_PROCESS = 2,
    SR_UNIX_DESTROY = 3,
};

typedef struct SrUnixInitArgs {
    uint64_t instance_id;
    uint32_t model_kind; /* BS_SR_MODEL_NAFNET=1, BS_SR_MODEL_RESRGAN=2 */
    uint32_t path_len;
    uint64_t path_ptr;   /* const char * */
    uint32_t out_status; /* BsErrorCode */
    uint32_t reserved;
} SrUnixInitArgs;

typedef struct SrUnixProcessArgs {
    uint64_t instance_id;
    uint32_t model_kind;
    uint32_t width;
    uint32_t height;
    uint32_t channels;     /* 3 (BGR CV_8UC3) */
    uint32_t scale_factor; /* 1 for NAFNet, 2 for ResrGan */
    uint32_t mode;         /* 0=auto(BAMBUSCAN_SR_MODE), 1=metal, 2=fallback */
    uint64_t src_ptr;      /* const uint8_t * */
    uint32_t src_bytes;
    uint32_t dst_bytes;
    uint64_t dst_ptr;      /* uint8_t * */
    uint32_t out_width;
    uint32_t out_height;
    uint32_t out_used_metal;
    uint32_t out_status;   /* BsErrorCode */
} SrUnixProcessArgs;

typedef struct SrUnixDestroyArgs {
    uint64_t instance_id;
    uint32_t out_status;
    uint32_t reserved;
} SrUnixDestroyArgs;

#ifdef __cplusplus
}
#endif

#endif /* RC_SUPER_RESOLUTION_UNIX_H */
