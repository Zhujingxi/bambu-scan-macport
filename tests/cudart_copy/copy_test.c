/* Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
 * See packaging/S1_HELPER_NOTICE.txt.
 * Drive the Wine entry points offline. Only IPC and memmove are intercepted.
 */
#include "bambuscan_unix_ipc.h"
#include <stdint.h>

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "case %u, line %d: %s\n", trials, __LINE__, #x); \
        exit(1); \
    } \
} while (0)

static unsigned trials, moves, requests, expected_requests, combined;
static size_t moved;
static uint32_t commands[2], reply;
static const uint64_t stream = UINT64_C(0xabc012345678);
static int ipc_result, batch_sync;

static int simulate(BsIpcClient *client, uint32_t cmd, const void *req, uint32_t n,
                    uint32_t *status, void **resp, uint32_t *len, int *fd) {
    CHECK(client && !moves && requests < expected_requests && cmd == commands[requests]);
    CHECK(status && !resp && !len && !fd);
    if (cmd == BS_CMD_STREAM_SYNC) {
        CHECK(n == sizeof(BsStreamOpReq) && ((const BsStreamOpReq *)req)->stream_id == stream);
    } else if (cmd == BS_CMD_LAUNCH_BATCH) {
        const BsBatchHeader *h = req;
        CHECK(n >= sizeof(*h) && h->stream_id == stream && h->op_count == 1);
        CHECK(h->sync_after == (uint32_t)batch_sync);
    } else {
        CHECK(cmd == BS_CMD_DEVICE_SYNC && !req && !n);
    }
    requests++;
    *status = reply;
    return ipc_result;
}

static void *record_move(void *d, const void *s, size_t n) {
    CHECK(requests == expected_requests);
    moves++;
    moved += n;
    return memmove(d, s, n);
}

#undef memmove
#define memmove record_move
#define bs_ipc_call simulate
#include "cudart64_12_unix.c"
#undef bs_ipc_call
#undef memmove

enum { CAP = 8192 };
static uint8_t actual[CAP], initial[CAP], oracle[CAP];
static SlabInfo slab = {.gpu_va = UINT64_C(0x12000000000), .size_bytes = CAP, .cpu_base = actual};
static HostRegRec pinned = {.dev_ptr = UINT64_C(0x33000000000), .size_bytes = CAP};
static ArrayRec array = {.array_handle = 19};
static BsBatchHeader batch_header;
static StreamBatch pending;

// Rotate between CPU, slab GPU and registered host handles to the same bytes.
static uint64_t address(size_t i, unsigned variant) {
    if (variant % 3 == 0) return (uintptr_t)(actual + i);
    if (variant % 3 == 1) return slab.gpu_va + i;
    return pinned.dev_ptr + i;
}

static void begin(int async, int batch) {
    trials++;
    memcpy(actual, initial, CAP);
    memcpy(oracle, initial, CAP);
    moves = 0;
    moved = 0;
    requests = 0;
    reply = BS_OK;
    ipc_result = 0;
    g_batch_count = batch;
    pending = (StreamBatch){.stream_id = stream, .buf = (uint8_t *)&batch_header,
                            .len = sizeof(batch_header), .cap = sizeof(batch_header), .op_count = 1};
    batch_sync = async;
    expected_requests = batch && !async ? 2 : 1;
    commands[0] = async ? BS_CMD_STREAM_SYNC : BS_CMD_DEVICE_SYNC;
    if (batch) commands[0] = BS_CMD_LAUNCH_BATCH;
    commands[1] = BS_CMD_DEVICE_SYNC;
}

static void finish(size_t bytes) {
    CHECK(requests == expected_requests);
    CHECK(moved == bytes);
    CHECK(!memcmp(actual, oracle, CAP));
    CHECK(!g_batch_count || !pending.op_count);
    CHECK(!pthread_mutex_trylock(&g_lock));
    CHECK(!pthread_mutex_unlock(&g_lock));
}

static void exercise(int use_array, size_t dst, size_t dp, size_t src, size_t sp,
                     size_t width, size_t rows, int async, int batch) {
    begin(async && !use_array, batch);
    CHECK(dst + (rows ? rows - 1 : 0) * dp + width <= CAP);
    CHECK(src + (rows ? rows - 1 : 0) * sp + width <= CAP);
    // Independent reference also covers touching ranges, partial overlap across
    // rows, repeated source/destination addresses, and different pitch values.
    for (size_t r = 0; r < rows; r++)
        memmove(oracle + dst + r * dp, oracle + src + r * sp, width);
    if (use_array) {
        size_t y = dp && dst > dp ? 1 : 0;
        size_t x = dst > y * dp ? 1 : 0;
        size_t base = dst - y * dp - x;
        array.cpu_ptr = (uintptr_t)(actual + base);
        array.pitch = (uint32_t)dp;
        array.size_bytes = CAP - base;
        CudartArrayCopyArgs a = {.dst_array = array.array_handle, .w_offset = x, .h_offset = y,
            .src_ptr = address(src, trials), .spitch = sp, .width_bytes = width, .height = rows,
            .stream_handle = stream, .is_async = async, .cuda_err = -1};
        CHECK(!__wine_unix_call_funcs[CUDART_UNIX_MEMCPY_2D_ARRAY](&a) && !a.cuda_err);
    } else {
        CudartMemcpy2DArgs a = {.dst = address(dst, trials + 1), .dpitch = dp,
            .src = address(src, trials), .spitch = sp, .width_bytes = width, .height = rows,
            .stream_handle = stream, .is_async = async, .cuda_err = -1};
        CHECK(!__wine_unix_call_funcs[CUDART_UNIX_MEMCPY_2D](&a) && !a.cuda_err);
    }
    finish(width * rows);
    if (width && rows > 1 && moves == 1) ++combined;
}

static void error_paths(void) {
    for (int async = 0; async <= 1; async++) {
        for (int fail = 0; fail <= 1; fail++) {
            begin(async, 0);
            reply = BS_ERR_INVALID_ARGUMENT;
            ipc_result = fail ? -1 : 0;
            CudartMemcpy2DArgs a = {.dst = address(128, 1), .src = address(0, 0),
                .width_bytes = 16, .height = 8, .spitch = 16, .dpitch = 16,
                .stream_handle = stream, .is_async = async, .cuda_err = -1};
            CHECK(!__wine_unix_call_funcs[CUDART_UNIX_MEMCPY_2D](&a));
            CHECK(a.cuda_err == (fail ? BS_CUDA_ERROR_LAUNCH_FAILED : BS_CUDA_ERROR_INVALID_VALUE));
            CHECK(!moves);
            finish(0);
        }
    }
    array.cpu_ptr = (uintptr_t)actual;
    array.pitch = 8;
    array.size_bytes = 32;
    // Missing handle, last row beyond capacity, width crossing end, wrapped last row.
    const CudartArrayCopyArgs bad[] = {
        {.dst_array = 0, .width_bytes = 8, .height = 2},
        {.dst_array = 19, .width_bytes = 8, .height = 5},
        {.dst_array = 19, .width_bytes = 8, .height = 4, .w_offset = 1},
        {.dst_array = 19, .width_bytes = 8, .height = 2, .h_offset = UINT64_MAX},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        begin(0, 0);
        CudartArrayCopyArgs a = bad[i];
        a.src_ptr = address(512, 1);
        a.spitch = 8;
        CHECK(!__wine_unix_call_funcs[CUDART_UNIX_MEMCPY_2D_ARRAY](&a));
        CHECK(a.cuda_err == BS_CUDA_ERROR_INVALID_VALUE);
        CHECK(!moves);
        finish(0);
    }
}

static void arithmetic(void) {
    // Pure integer guard tests. Deliberately invalid addresses are never dereferenced.
    CHECK(!contiguous_2d_bytes(0, 4, 100, 4, 4, 4));
    CHECK(!contiguous_2d_bytes(100, 4, 0, 4, 4, 4));
    CHECK(!contiguous_2d_bytes(100, 0, 200, 0, 0, 4));
    CHECK(!contiguous_2d_bytes(100, 4, 200, 4, 4, 0));
    CHECK(!contiguous_2d_bytes(100, 4, 200, 4, 4, 1));
    CHECK(!contiguous_2d_bytes(100, 2, 200, 2, 2, SIZE_MAX / 2 + 2));
    CHECK(!contiguous_2d_bytes(100, UINT64_MAX, 200, UINT64_MAX, UINT64_MAX, 2));
    CHECK(!contiguous_2d_bytes(UINTPTR_MAX - 7, 4, 100, 4, 4, 2));
    CHECK(!contiguous_2d_bytes(100, 4, UINTPTR_MAX - 7, 4, 4, 2));
    CHECK(contiguous_2d_bytes(100, 4, UINTPTR_MAX - 8, 4, 4, 2) == 8);
    CHECK(contiguous_2d_bytes(108, 4, 100, 4, 4, 2) == 8);
    CHECK(!contiguous_2d_bytes(107, 4, 100, 4, 4, 2));
    CHECK(!contiguous_2d_bytes(100, 4, 107, 4, 4, 2));
    CHECK(contiguous_2d_bytes(1, 512, 4097, 512, 512, 8) == 4096);
    CHECK(!contiguous_2d_bytes(1, 513, 4097, 513, 513, 7));
    CHECK(!contiguous_2d_bytes(1, 65537, 200000, 65537, 65537, 3));
}

static void overlap_cases(int use_array) {
    for (size_t width = 1; width <= 16; ++width) {
        size_t pitches[] = {0, width - 1, width, width + 1, width + 5};
        for (size_t rows = 1; rows <= 9; ++rows) {
            size_t span = width * rows;
            size_t offsets[] = {0, 1, width, width - 1, span - 1, span, span + 1, 2 * span};
            for (size_t i = 0; i < sizeof(pitches) / sizeof(*pitches); ++i) {
                for (size_t j = 0; j < sizeof(pitches) / sizeof(*pitches); ++j) {
                    for (size_t k = 0; k < sizeof(offsets) / sizeof(*offsets); ++k) {
                        int batch = (i + j + k) % 3 == 0;
                        size_t left = 123, right = left + offsets[k];
                        exercise(use_array, left, pitches[i], right, pitches[j], width, rows, 0, batch);
                        exercise(use_array, right, pitches[i], left, pitches[j], width, rows, 1, batch);
                    }
                }
            }
        }
    }
}

int main(void) {
    for (unsigned i = 0; i < CAP; i++) initial[i] = (uint8_t)((i * 977u) ^ (i >> 4) ^ (i >> 7));
    g_slabs = &slab;
    g_slab_count = 1;
    pinned.host_ptr = (uintptr_t)actual;
    g_host_regs = &pinned;
    g_host_reg_count = 1;
    g_arrays = &array;
    g_arr_count = 1;
    g_batches = &pending;
    arithmetic();
    for (int use_array = 0; use_array <= 1; ++use_array) {
        overlap_cases(use_array);
        exercise(use_array, 512, 64, 0, 64, 0, 8, 0, 0);
        CHECK(!moves);
        exercise(use_array, 512, 64, 0, 64, 64, 0, 1, 0);
        CHECK(!moves);
        exercise(use_array, 4096, 64, 0, 64, 64, 64, 1, 1);
        CHECK(moves == 1);
        exercise(use_array, 0, 4096, 4096, 4096, 4096, 1, 0, 1);
        CHECK(moves == 1);
        exercise(use_array, 17, 511, 23, 511, 511, 7, 1, 0);
        CHECK(moves == 7);
        // With a one-row forward shift, every row must receive the first
        // row's contents even if the handles look far apart before translation.
        exercise(use_array, 64, 32, 32, 32, 32, 8, 1, 1);
        CHECK(moves == 8);
        exercise(use_array, 32, 32, 32, 32, 32, 8, 0, 0);
        CHECK(moves == 8);
        // Touching ranges, both directions. Verify the fast path itself as
        // well as the final bytes, including the 512/513 boundary.
        for (size_t width = 1; width <= 2048; ++width) {
            size_t rows = width <= 512 ? 8 : 4096 / width;
            size_t span = rows * width;
            size_t expected = width <= 512 ? 1 : rows;
            exercise(use_array, span, width, 0, width, width, rows, 1, 0);
            CHECK(moves == expected);
            exercise(use_array, 0, width, span, width, width, rows, 0, 1);
            CHECK(moves == expected);
        }
    }
    error_paths();
    CHECK(combined > 0);
    printf("PASS %u calls, %u combined, bytes and guards identical, sync and errors preserved\n", trials, combined);
    return 0;
}
