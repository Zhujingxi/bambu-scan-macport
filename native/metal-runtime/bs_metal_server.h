#ifndef BS_METAL_SERVER_H
#define BS_METAL_SERVER_H

#include "../../include/bambuscan_protocol.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BsMetalContext BsMetalContext;

BsMetalContext *bs_metal_context_create(void);
void bs_metal_context_destroy(BsMetalContext *ctx);

/*
 * Handle one AF_UNIX protocol request for GPU/Metal commands (1..64).
 * On return, caller must free(*out_payload) if non-NULL, and close(*out_fd) if >= 0
 * after sending over SCM_RIGHTS.
 * Returns 0 on handled (status is in out_hdr->status), -1 on fatal/unrecognized error.
 */
int bs_metal_handle_request(
    BsMetalContext    *ctx,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    uint32_t           payload_len,
    BsMsgHeader       *out_hdr,
    uint8_t          **out_payload,
    int               *out_fd
);

/* Client-scoped variant: tags created resources with client_id for cleanup on disconnect/reset. */
int bs_metal_handle_request_for_client(
    BsMetalContext    *ctx,
    uint64_t           client_id,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    uint32_t           payload_len,
    BsMsgHeader       *out_hdr,
    uint8_t          **out_payload,
    int               *out_fd
);

/* Releases all Metal/SHM resources owned by a disconnected client connection. */
void bs_metal_client_disconnect(BsMetalContext *ctx, uint64_t client_id);

/* Helper for standalone server / tests: sends header + optional payload + optional SCM_RIGHTS fd. */
int bs_metal_send_response(
    int                client_fd,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    int                fd_to_send
);

#ifdef __cplusplus
}
#endif

#endif /* BS_METAL_SERVER_H */
