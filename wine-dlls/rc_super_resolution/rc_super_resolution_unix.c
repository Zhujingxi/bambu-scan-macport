#include "rc_super_resolution_unix.h"
#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t (*unixlib_entry_t)(void *args);

#define WINE_STATUS_SUCCESS           0x00000000u
#define WINE_STATUS_UNSUCCESSFUL      0xC0000001u
#define WINE_STATUS_INVALID_PARAMETER 0xC000000Du
#define WINE_STATUS_NO_MEMORY         0xC0000017u

static BsIpcClient g_ipc_client = { PTHREAD_MUTEX_INITIALIZER, -1, 1, 0 };

static uint32_t sr_unix_attach(void *args) {
    (void)args;
    return WINE_STATUS_SUCCESS;
}

static uint32_t sr_unix_init(void *raw_args) {
    SrUnixInitArgs *a = (SrUnixInitArgs *)raw_args;
    if (!a || a->instance_id == 0 ||
        (a->model_kind != BS_SR_MODEL_NAFNET && a->model_kind != BS_SR_MODEL_RESRGAN)) {
        if (a) a->out_status = BS_ERR_INVALID_ARGUMENT;
        return WINE_STATUS_INVALID_PARAMETER;
    }
    if (a->path_len > 65536u || (a->path_len > 0 && a->path_ptr == 0)) {
        a->out_status = BS_ERR_INVALID_ARGUMENT;
        return WINE_STATUS_INVALID_PARAMETER;
    }

    uint32_t req_len = (uint32_t)sizeof(BsSrInitReq) + a->path_len;
    uint8_t *req_buf = (uint8_t *)malloc(req_len);
    if (!req_buf) {
        a->out_status = BS_ERR_OUT_OF_MEMORY;
        return WINE_STATUS_NO_MEMORY;
    }

    BsSrInitReq req;
    req.instance_id = a->instance_id;
    req.model_kind  = a->model_kind;
    req.path_len    = a->path_len;
    memcpy(req_buf, &req, sizeof(req));
    if (a->path_len > 0) {
        memcpy(req_buf + sizeof(req), (const void *)(uintptr_t)a->path_ptr, a->path_len);
    }

    uint32_t status = BS_ERR_IO;
    void    *resp = NULL;
    uint32_t resp_len = 0;
    int rc = bs_ipc_call(&g_ipc_client, BS_CMD_SR_INIT, req_buf, req_len,
                         &status, &resp, &resp_len, NULL);
    free(req_buf);
    free(resp);

    a->out_status = (rc == 0) ? status : BS_ERR_IO;
    return (rc == 0 && status == BS_OK) ? WINE_STATUS_SUCCESS : WINE_STATUS_UNSUCCESSFUL;
}

static uint32_t sr_unix_process(void *raw_args) {
    SrUnixProcessArgs *a = (SrUnixProcessArgs *)raw_args;
    if (!a || a->instance_id == 0 || a->src_ptr == 0 || a->dst_ptr == 0 ||
        a->width == 0 || a->height == 0 || a->channels != 3u ||
        (a->scale_factor != 1u && a->scale_factor != 2u) ||
        (a->model_kind != BS_SR_MODEL_NAFNET && a->model_kind != BS_SR_MODEL_RESRGAN)) {
        if (a) a->out_status = BS_ERR_INVALID_ARGUMENT;
        return WINE_STATUS_INVALID_PARAMETER;
    }

    uint64_t expected_src = (uint64_t)a->width * (uint64_t)a->height * (uint64_t)a->channels;
    uint64_t expected_dst = (uint64_t)a->width * (uint64_t)a->scale_factor *
                            (uint64_t)a->height * (uint64_t)a->scale_factor * (uint64_t)a->channels;
    if (expected_src == 0 || expected_dst == 0 ||
        expected_src > UINT32_MAX - sizeof(BsSrProcessReq) ||
        expected_dst > UINT32_MAX - sizeof(BsSrProcessResp) ||
        a->src_bytes != (uint32_t)expected_src ||
        a->dst_bytes != (uint32_t)expected_dst) {
        a->out_status = BS_ERR_INVALID_ARGUMENT;
        return WINE_STATUS_INVALID_PARAMETER;
    }

    uint32_t req_len = (uint32_t)sizeof(BsSrProcessReq) + a->src_bytes;
    uint8_t *req_buf = (uint8_t *)malloc(req_len);
    if (!req_buf) {
        a->out_status = BS_ERR_OUT_OF_MEMORY;
        return WINE_STATUS_NO_MEMORY;
    }

    BsSrProcessReq req;
    req.instance_id  = a->instance_id;
    req.model_kind   = a->model_kind;
    req.width        = a->width;
    req.height       = a->height;
    req.channels     = a->channels;
    req.scale_factor = a->scale_factor;
    req.src_bytes    = a->src_bytes;
    req.dst_bytes    = a->dst_bytes;
    req.mode         = a->mode;
    memcpy(req_buf, &req, sizeof(req));
    memcpy(req_buf + sizeof(req), (const void *)(uintptr_t)a->src_ptr, a->src_bytes);

    uint32_t status = BS_ERR_IO;
    void    *resp = NULL;
    uint32_t resp_len = 0;
    int rc = bs_ipc_call(&g_ipc_client, BS_CMD_SR_PROCESS, req_buf, req_len,
                         &status, &resp, &resp_len, NULL);
    free(req_buf);

    if (rc != 0 || status != BS_OK || !resp || resp_len < sizeof(BsSrProcessResp)) {
        free(resp);
        a->out_status = (rc == 0) ? status : BS_ERR_IO;
        return WINE_STATUS_UNSUCCESSFUL;
    }

    BsSrProcessResp r;
    memcpy(&r, resp, sizeof(r));
    if (r.dst_bytes != a->dst_bytes || resp_len != sizeof(BsSrProcessResp) + r.dst_bytes) {
        free(resp);
        a->out_status = BS_ERR_IO;
        return WINE_STATUS_UNSUCCESSFUL;
    }

    memcpy((void *)(uintptr_t)a->dst_ptr, (const uint8_t *)resp + sizeof(BsSrProcessResp), r.dst_bytes);
    free(resp);

    a->out_width      = r.out_width;
    a->out_height     = r.out_height;
    a->out_used_metal = r.used_metal;
    a->out_status     = BS_OK;
    return WINE_STATUS_SUCCESS;
}

static uint32_t sr_unix_destroy(void *raw_args) {
    SrUnixDestroyArgs *a = (SrUnixDestroyArgs *)raw_args;
    if (!a || a->instance_id == 0) {
        if (a) a->out_status = BS_ERR_INVALID_ARGUMENT;
        return WINE_STATUS_INVALID_PARAMETER;
    }

    uint64_t id = a->instance_id;
    uint32_t status = BS_ERR_IO;
    void    *resp = NULL;
    uint32_t resp_len = 0;
    int rc = bs_ipc_call(&g_ipc_client, BS_CMD_SR_DESTROY, &id, (uint32_t)sizeof(id),
                         &status, &resp, &resp_len, NULL);
    free(resp);

    a->out_status = (rc == 0) ? status : BS_ERR_IO;
    return (rc == 0 && status == BS_OK) ? WINE_STATUS_SUCCESS : WINE_STATUS_UNSUCCESSFUL;
}

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_funcs[] = {
    sr_unix_attach,
    sr_unix_init,
    sr_unix_process,
    sr_unix_destroy,
};

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_wow64_funcs[] = {
    sr_unix_attach,
    sr_unix_init,
    sr_unix_process,
    sr_unix_destroy,
};
