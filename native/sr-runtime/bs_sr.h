#ifndef BS_SR_H
#define BS_SR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Dispatch a Super-Resolution command (BS_CMD_SR_INIT, BS_CMD_SR_PROCESS,
 * BS_CMD_SR_DESTROY) on macOS arm64 using Metal/MPS or CPU fallback.
 *
 * Returns 0 on protocol-level handling (check *out_status for BsErrorCode).
 * If *out_resp is set non-NULL, caller must free(*out_resp).
 */
int bs_sr_handle_request(
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
);

/* Client-scoped variant and disconnect cleanup. */
int bs_sr_handle_request_for_client(
    uint64_t    client_id,
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
);

void bs_sr_client_disconnect(uint64_t client_id);

#ifdef __cplusplus
}
#endif

#endif /* BS_SR_H */
