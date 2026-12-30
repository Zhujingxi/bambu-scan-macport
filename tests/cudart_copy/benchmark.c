/* Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
 * See packaging/S1_HELPER_NOTICE.txt.
 *
 * Link two builds of the bridge and time the same requests in alternating
 * order. Both use the Wine dispatch table, real mutex and a local sync reply.
 */
#include "bambuscan_unix_ipc.h"
#include <time.h>

static int sync_reply(BsIpcClient *client, uint32_t cmd, const void *req, uint32_t n,
                      uint32_t *status, void **resp, uint32_t *len, int *fd) {
    if (!client || cmd != BS_CMD_DEVICE_SYNC || req || n || !status || resp || len || fd)
        abort();
    *status = BS_OK;
    return 0;
}

#define bs_ipc_call sync_reply
#include "cudart64_12_unix.c"
#undef bs_ipc_call

#ifdef BASELINE
/* The baseline object has its own globals and dispatch table. */
void setup_baseline(ArrayRec *array) {
    g_arrays = array;
    g_arr_count = 1;
}
#else
extern const unixlib_entry_t baseline_funcs[];
extern void setup_baseline(ArrayRec *array);

enum { SAMPLES = 11, REPEATS = 12, BYTES = 2 * 1024 * 1024 };
static uint8_t src[BYTES], dst[BYTES];

static double now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int compare(const void *lhs, const void *rhs) {
    double a = *(const double *)lhs, b = *(const double *)rhs;
    return (a > b) - (a < b);
}

static void measure(int use_array, unsigned width, unsigned padding) {
    unsigned pitch = width + padding;
    unsigned rows = BYTES / pitch;
    static ArrayRec array = {.array_handle = 19, .cpu_ptr = (uintptr_t)dst, .size_bytes = BYTES};
    array.pitch = pitch;
    g_arrays = &array;
    g_arr_count = 1;
    setup_baseline(&array);
    CudartMemcpy2DArgs linear = {
        .dst = (uintptr_t)dst, .dpitch = pitch, .src = (uintptr_t)src,
        .spitch = pitch, .width_bytes = width, .height = rows
    };
    CudartArrayCopyArgs upload = {
        .dst_array = array.array_handle, .src_ptr = (uintptr_t)src,
        .spitch = pitch, .width_bytes = width, .height = rows
    };
    int index = use_array ? CUDART_UNIX_MEMCPY_2D_ARRAY : CUDART_UNIX_MEMCPY_2D;
    void *args = use_array ? (void *)&upload : (void *)&linear;
    unixlib_entry_t copy[] = {baseline_funcs[index], __wine_unix_call_funcs[index]};
    double times[2][SAMPLES];
    int wins = 0;
    // Leave padding and any incomplete final row zero for the full-buffer check.
    for (size_t i = 0; i < BYTES; ++i)
        src[i] = i < rows * pitch && i % pitch < width ? (uint8_t)(i ^ (i >> 8)) : 0;
    for (int round = 0; round <= SAMPLES; ++round) {
        src[0]++;
        for (int order = 0; order < 2; ++order) {
            int variant = (round + order) % 2;
            memset(dst, 0, BYTES);
            double start = now_us();
            for (int i = 0; i < REPEATS; ++i) {
                if (copy[variant](args)) abort();
            }
            double elapsed = (now_us() - start) / REPEATS;
            if (round) times[variant][round - 1] = elapsed;
            if (linear.cuda_err || upload.cuda_err || memcmp(dst, src, BYTES))
                abort();
        }
        if (round && times[1][round - 1] < times[0][round - 1]) ++wins;
    }
    for (int i = 0; i < 2; ++i) qsort(times[i], SAMPLES, sizeof(double), compare);
    double before = times[0][SAMPLES / 2], after = times[1][SAMPLES / 2];
    printf("%-7s %5u %5u %7u %9.2f %9.2f %6.2fx %2d/%d\n",
           use_array ? "array" : "linear", width, pitch, rows, before, after, before / after, wins, SAMPLES);
}

int main(void) {
    const unsigned widths[] = {16, 32, 64, 128, 256, 512, 513, 4096};
    puts("Median microseconds per call, synthetic CPU buffers, simulated sync");
    puts("path    width pitch    rows   rowwise   current speedup   wins");
    for (int use_array = 0; use_array <= 1; ++use_array) {
        for (size_t i = 0; i < sizeof(widths) / sizeof(*widths); ++i)
            measure(use_array, widths[i], 0);
        measure(use_array, 64, 16);
    }
    return 0;
}
#endif
