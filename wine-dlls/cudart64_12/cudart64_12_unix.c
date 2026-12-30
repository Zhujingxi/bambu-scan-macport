#define _GNU_SOURCE
#include "cudart_unixlib.h"
#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"

#include <ctype.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

/* Standard CUDA error codes */
enum {
    BS_CUDA_SUCCESS                        = 0,
    BS_CUDA_ERROR_INVALID_VALUE            = 1,
    BS_CUDA_ERROR_MEMORY_ALLOCATION        = 2,
    BS_CUDA_ERROR_INITIALIZATION           = 3,
    BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION  = 98,
    BS_CUDA_ERROR_INVALID_RESOURCE_HANDLE  = 400,
    BS_CUDA_ERROR_NOT_READY                = 600,
    BS_CUDA_ERROR_HOST_ALREADY_REGISTERED  = 712,
    BS_CUDA_ERROR_LAUNCH_FAILED            = 719,
    BS_CUDA_ERROR_NOT_SUPPORTED            = 801,
    BS_CUDA_ERROR_UNKNOWN                  = 999
};

enum {
    BS_MEMCPY_H2H = 0,
    BS_MEMCPY_H2D = 1,
    BS_MEMCPY_D2H = 2,
    BS_MEMCPY_D2D = 3,
    BS_MEMCPY_DEFAULT = 4
};

#define DEFAULT_ARENA_SLAB_BYTES (4ull * 1024ull * 1024ull)
#define MAX_CACHED_SLAB_BYTES    (16ull * 1024ull * 1024ull)
#define CPU_FILL_MAX_BYTES       4096u
#define ALLOC_ALIGN              256ull
#define BATCH_MAX_OPS            64u
#define BATCH_MAX_BYTES          (128u * 1024u)

typedef struct FreeRange {
    uint64_t off;
    uint64_t len;
} FreeRange;

typedef struct SlabInfo {
    uint64_t   slab_id;
    uint64_t   generation;
    uint64_t   gpu_va;
    uint64_t   size_bytes;
    uint8_t   *cpu_base;
    int        dedicated;
    FreeRange *frees;
    size_t     free_count;
    size_t     free_cap;
} SlabInfo;

typedef struct AllocRec {
    uint64_t cpu_ptr;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint64_t requested_bytes;
    size_t   slab_idx;
    uint64_t off;
} AllocRec;

typedef struct ParamLayout {
    uint32_t offset;
    uint32_t size;
    uint8_t  can_be_ptr;
} ParamLayout;

typedef struct KernelRec {
    uint64_t     host_fun;
    uint64_t     module_id;
    uint64_t     kernel_handle;
    char        *name;
    uint32_t     param_total_bytes;
    uint32_t     static_shared_bytes;
    uint32_t     max_threads_per_block;
    uint32_t     num_regs;
    uint32_t     compile_ok;
    ParamLayout *params;
    uint32_t     param_count;
    CudartFuncAttrsArgs attrs;
    uint64_t     attrs_generation;
} KernelRec;

typedef struct VarRec {
    uint64_t host_var;
    uint64_t module_id;
    char    *device_name;
    uint64_t size_bytes;
} VarRec;

typedef struct ModuleRec {
    uint64_t     fatbin_handle;
    uint64_t     module_id;
    uint64_t     const_gpu_va;
    uint64_t     const_size_bytes;
    KernelRec   *kernels;
    size_t       kernel_count;
} ModuleRec;

typedef struct StreamBatch {
    uint64_t stream_id;
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    uint32_t op_count;
} StreamBatch;

typedef struct HostRegRec {
    uint64_t host_ptr;
    uint64_t size_bytes;
    uint64_t dev_ptr;
} HostRegRec;

static pthread_mutex_t g_default_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *g_active_lock = &g_default_lock;
#define g_lock (*g_active_lock)

static BsIpcClient g_ipc = { PTHREAD_MUTEX_INITIALIZER, -1, 0, 0 };
static int g_initialized = 0;
static BsInitResp g_init_resp;

static SlabInfo *g_slabs = NULL;
static size_t g_slab_count = 0, g_slab_cap = 0;

/* One idle dedicated slab per client. Its index survives g_slabs reallocations. */
static size_t g_cached_slab = SIZE_MAX;
static time_t g_cached_at;

static AllocRec *g_allocs = NULL;
static size_t g_alloc_count = 0, g_alloc_cap = 0;

static ModuleRec **g_modules = NULL;
static size_t g_mod_count = 0, g_mod_cap = 0;
static uint64_t g_next_module_id = 1;

static KernelRec **g_func_map = NULL;
static size_t g_func_map_count = 0, g_func_map_cap = 0;

static VarRec *g_vars = NULL;
static size_t g_var_count = 0, g_var_cap = 0;

static StreamBatch *g_batches = NULL;
static size_t g_batch_count = 0, g_batch_cap = 0;

/* A collision only loses a cache hit. Only events created on this
 * connection can be cached, and a new recording clears completion. */
typedef struct EventSlot {
    uint64_t id;
    uint64_t generation;
    bool complete;
} EventSlot;

static EventSlot g_events[64];

static EventSlot *event_slot(uint64_t id) {
    return &g_events[id % (sizeof(g_events) / sizeof(g_events[0]))];
}

static HostRegRec *g_host_regs = NULL;
static size_t g_host_reg_count = 0, g_host_reg_cap = 0;

/* BAMBUSCAN_CUDA_TRACE=1: log kernel registration failures, launches and batch errors to stderr (Wine log). */
static int cuda_trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("BAMBUSCAN_CUDA_TRACE") != NULL;
    return on;
}
#define CUDA_TRACE(...) do { if (cuda_trace_on()) fprintf(stderr, "[cudart] " __VA_ARGS__); } while (0)

#ifdef PTHREAD_MUTEX_POLICY_FAIRSHARE_NP
/* Long device and stream syncs hold g_lock. Prefer FAIRSHARE so repeated syncs
 * cannot jump ahead of waiting threads. Select the separate mutex at load time
 * only after it initializes successfully, keeping the static default on error. */
__attribute__((constructor)) static void glock_init_fair(void) {
    static pthread_mutex_t fair_lock;
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc != 0) { CUDA_TRACE("g_lock: mutexattr_init failed (%d), keeping default policy\n", rc); return; }
    rc = pthread_mutexattr_setpolicy_np(&attr, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    if (rc == 0) rc = pthread_mutex_init(&fair_lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc == 0) g_active_lock = &fair_lock;
    else CUDA_TRACE("g_lock: fairshare policy not applied (%d), keeping default policy\n", rc);
}
#endif

static inline uint64_t align_up_u64(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return ((v + a - 1) / a) * a;
}

static inline uint32_t align_up_u32(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return ((v + a - 1) / a) * a;
}

static int map_bs_err(uint32_t st) {
    switch (st) {
        case BS_OK: return BS_CUDA_SUCCESS;
        case BS_ERR_INVALID_ARGUMENT: return BS_CUDA_ERROR_INVALID_VALUE;
        case BS_ERR_OUT_OF_MEMORY: return BS_CUDA_ERROR_MEMORY_ALLOCATION;
        case BS_ERR_NOT_FOUND: return BS_CUDA_ERROR_NOT_READY;
        case BS_ERR_NOT_SUPPORTED: return BS_CUDA_ERROR_NOT_SUPPORTED;
        case BS_ERR_COMPILE_FAILED:
        case BS_ERR_UNSUPPORTED_PTX: return BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION;
        default: return BS_CUDA_ERROR_UNKNOWN;
    }
}

static int ensure_engine_ready_locked(void) {
    if (g_initialized) return 0;
    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_INIT, NULL, 0, &st, &resp, &rlen, NULL) != 0) {
        return BS_CUDA_ERROR_INITIALIZATION;
    }
    if (st != BS_OK || !resp || rlen < sizeof(BsInitResp)) {
        free(resp);
        return BS_CUDA_ERROR_INITIALIZATION;
    }
    memcpy(&g_init_resp, resp, sizeof(BsInitResp));
    free(resp);
    g_initialized = 1;
    return BS_CUDA_SUCCESS;
}

static int find_slab_by_cpu(uint64_t cpu_ptr, uint64_t *out_gpu_va) {
    for (size_t i = 0; i < g_slab_count; ++i) {
        SlabInfo *s = &g_slabs[i];
        if (!s->cpu_base || i == g_cached_slab) continue;
        uint64_t base = (uint64_t)(uintptr_t)s->cpu_base;
        if (cpu_ptr >= base && cpu_ptr < base + s->size_bytes) {
            if (out_gpu_va) *out_gpu_va = s->gpu_va + (cpu_ptr - base);
            return 1;
        }
    }
    return 0;
}

static int find_slab_by_gpu(uint64_t gpu_va, uint64_t *out_cpu_ptr) {
    for (size_t i = 0; i < g_slab_count; ++i) {
        SlabInfo *s = &g_slabs[i];
        if (!s->cpu_base || i == g_cached_slab) continue;
        if (gpu_va >= s->gpu_va && gpu_va < s->gpu_va + s->size_bytes) {
            if (out_cpu_ptr) *out_cpu_ptr = (uint64_t)(uintptr_t)s->cpu_base + (gpu_va - s->gpu_va);
            return 1;
        }
    }
    return 0;
}

static uint64_t ptr_to_gpu_va(uint64_t ptr, int *is_dev) {
    uint64_t g = 0;
    if (find_slab_by_cpu(ptr, &g)) {
        if (is_dev) *is_dev = 1;
        return g;
    }
    for (size_t i = 0; i < g_host_reg_count; ++i) {
        if (ptr >= g_host_regs[i].host_ptr &&
            ptr < g_host_regs[i].host_ptr + g_host_regs[i].size_bytes) {
            if (is_dev) *is_dev = 1;
            return g_host_regs[i].dev_ptr + (ptr - g_host_regs[i].host_ptr);
        }
    }
    if (find_slab_by_gpu(ptr, NULL)) {
        if (is_dev) *is_dev = 1;
        return ptr;
    }
    if (is_dev) *is_dev = 0;
    return ptr;
}

static uint64_t ptr_to_cpu_ptr(uint64_t ptr, int *is_dev) {
    if (find_slab_by_cpu(ptr, NULL)) {
        if (is_dev) *is_dev = 1;
        return ptr;
    }
    uint64_t c = 0;
    if (find_slab_by_gpu(ptr, &c)) {
        if (is_dev) *is_dev = 1;
        return c;
    }
    for (size_t i = 0; i < g_host_reg_count; ++i) {
        if (ptr >= g_host_regs[i].dev_ptr &&
            ptr < g_host_regs[i].dev_ptr + g_host_regs[i].size_bytes) {
            if (is_dev) *is_dev = 1;
            return g_host_regs[i].host_ptr + (ptr - g_host_regs[i].dev_ptr);
        }
    }
    if (is_dev) *is_dev = 0;
    return ptr;
}

static void slab_add_free_range(SlabInfo *s, uint64_t off, uint64_t len) {
    if (len == 0) return;
    if (s->free_count == s->free_cap) {
        size_t nc = s->free_cap ? s->free_cap * 2 : 16;
        s->frees = (FreeRange *)realloc(s->frees, nc * sizeof(FreeRange));
        s->free_cap = nc;
    }
    /* Insert sorted by offset and coalesce neighbors */
    size_t pos = 0;
    while (pos < s->free_count && s->frees[pos].off < off) pos++;
    memmove(&s->frees[pos + 1], &s->frees[pos], (s->free_count - pos) * sizeof(FreeRange));
    s->frees[pos].off = off;
    s->frees[pos].len = len;
    s->free_count++;

    if (pos + 1 < s->free_count && s->frees[pos].off + s->frees[pos].len == s->frees[pos + 1].off) {
        s->frees[pos].len += s->frees[pos + 1].len;
        memmove(&s->frees[pos + 1], &s->frees[pos + 2], (s->free_count - pos - 2) * sizeof(FreeRange));
        s->free_count--;
    }
    if (pos > 0 && s->frees[pos - 1].off + s->frees[pos - 1].len == s->frees[pos].off) {
        s->frees[pos - 1].len += s->frees[pos].len;
        memmove(&s->frees[pos], &s->frees[pos + 1], (s->free_count - pos - 1) * sizeof(FreeRange));
        s->free_count--;
    }
}

static int alloc_new_slab_locked(uint64_t min_size, int dedicated, size_t *out_idx) {
    uint64_t req_sz = dedicated ? align_up_u64(min_size, BAMBUSCAN_PAGE_SIZE)
                                : align_up_u64(min_size > DEFAULT_ARENA_SLAB_BYTES ? min_size : DEFAULT_ARENA_SLAB_BYTES, BAMBUSCAN_PAGE_SIZE);
    BsShmAllocReq req;
    memset(&req, 0, sizeof(req));
    req.size_bytes = req_sz;
    req.slab_hint = dedicated ? 0u : 1u;

    uint32_t st = BS_ERR_IO;
    void *resp_raw = NULL;
    uint32_t rlen = 0;
    int fd = -1;
    if (bs_ipc_call(&g_ipc, BS_CMD_SHM_ALLOC, &req, sizeof(req), &st, &resp_raw, &rlen, &fd) != 0) {
        return BS_CUDA_ERROR_MEMORY_ALLOCATION;
    }
    if (st != BS_OK || !resp_raw || rlen < sizeof(BsShmAllocResp) || fd < 0) {
        free(resp_raw);
        if (fd >= 0) close(fd);
        return BS_CUDA_ERROR_MEMORY_ALLOCATION;
    }
    BsShmAllocResp resp;
    memcpy(&resp, resp_raw, sizeof(resp));
    free(resp_raw);

    void *cpu = MAP_FAILED;
    mach_vm_address_t req_addr = (mach_vm_address_t)resp.gpu_va;
    if (req_addr >= 0x10000ull) {
        kern_return_t kr = mach_vm_allocate(mach_task_self(), &req_addr, (mach_vm_size_t)resp.size_bytes, VM_FLAGS_FIXED);
        if (kr == KERN_SUCCESS) {
            cpu = mmap((void *)req_addr, (size_t)resp.size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            if (cpu != (void *)req_addr) {
                if (cpu != MAP_FAILED) munmap(cpu, (size_t)resp.size_bytes);
                mach_vm_deallocate(mach_task_self(), req_addr, (mach_vm_size_t)resp.size_bytes);
                cpu = MAP_FAILED;
            }
        }
    }
    if (cpu == MAP_FAILED) {
        cpu = mmap(NULL, (size_t)resp.size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    close(fd);
    if (cpu == MAP_FAILED) {
        BsShmFreeReq freq = { resp.slab_id };
        bs_ipc_call(&g_ipc, BS_CMD_SHM_FREE, &freq, sizeof(freq), NULL, NULL, NULL, NULL);
        return BS_CUDA_ERROR_MEMORY_ALLOCATION;
    }

    size_t idx = 0;
    while (idx < g_slab_count && g_slabs[idx].cpu_base) ++idx;
    if (idx == g_slab_cap) {
        size_t nc = g_slab_cap ? g_slab_cap * 2 : 16;
        g_slabs = (SlabInfo *)realloc(g_slabs, nc * sizeof(SlabInfo));
        g_slab_cap = nc;
    }
    if (idx == g_slab_count) ++g_slab_count;
    SlabInfo *s = &g_slabs[idx];
    memset(s, 0, sizeof(*s));
    s->slab_id = resp.slab_id;
    s->generation = g_ipc.generation;
    s->gpu_va = resp.gpu_va;
    s->size_bytes = resp.size_bytes;
    s->cpu_base = (uint8_t *)cpu;
    s->dedicated = dedicated;
    if (!dedicated) slab_add_free_range(s, 0, resp.size_bytes);
    *out_idx = idx;
    return BS_CUDA_SUCCESS;
}

static StreamBatch *get_or_create_batch_locked(uint64_t stream_id) {
    for (size_t i = 0; i < g_batch_count; ++i) {
        if (g_batches[i].stream_id == stream_id) return &g_batches[i];
    }
    if (g_batch_count == g_batch_cap) {
        size_t nc = g_batch_cap ? g_batch_cap * 2 : 16;
        g_batches = (StreamBatch *)realloc(g_batches, nc * sizeof(StreamBatch));
        g_batch_cap = nc;
    }
    StreamBatch *sb = &g_batches[g_batch_count++];
    memset(sb, 0, sizeof(*sb));
    sb->stream_id = stream_id;
    return sb;
}

static void batch_ensure_space(StreamBatch *sb, size_t extra) {
    if (!sb->buf) {
        sb->cap = 4096;
        sb->buf = (uint8_t *)malloc(sb->cap);
        sb->len = sizeof(BsBatchHeader);
        memset(sb->buf, 0, sizeof(BsBatchHeader));
    }
    while (sb->len + extra > sb->cap) {
        sb->cap *= 2;
        sb->buf = (uint8_t *)realloc(sb->buf, sb->cap);
    }
}

static int flush_batch_locked(StreamBatch *sb, int sync_after) {
    if (!sb || sb->op_count == 0) return BS_CUDA_SUCCESS;
    BsBatchHeader *hdr = (BsBatchHeader *)sb->buf;
    hdr->stream_id = sb->stream_id;
    hdr->op_count = sb->op_count;
    hdr->sync_after = sync_after ? 1u : 0u;

    uint32_t st = BS_ERR_IO;
    int rc = bs_ipc_call(&g_ipc, BS_CMD_LAUNCH_BATCH, sb->buf, (uint32_t)sb->len, &st, NULL, NULL, NULL);
    if (rc != 0 || st != 0) CUDA_TRACE("batch stream=%#llx ops=%u failed: ipc_rc=%d status=%u\n",
                                       (unsigned long long)sb->stream_id, sb->op_count, rc, st);
    sb->len = sizeof(BsBatchHeader);
    sb->op_count = 0;
    if (rc != 0) return BS_CUDA_ERROR_LAUNCH_FAILED;
    return map_bs_err(st);
}

static int flush_stream_locked(uint64_t stream_id, int sync_after) {
    StreamBatch *sb = NULL;
    for (size_t i = 0; i < g_batch_count; ++i) {
        if (g_batches[i].stream_id == stream_id) { sb = &g_batches[i]; break; }
    }
    if (sb && sb->op_count > 0) {
        return flush_batch_locked(sb, sync_after);
    }
    if (sync_after) {
        BsStreamOpReq req = { stream_id };
        uint32_t st = BS_ERR_IO;
        if (bs_ipc_call(&g_ipc, BS_CMD_STREAM_SYNC, &req, sizeof(req), &st, NULL, NULL, NULL) != 0) {
            return BS_CUDA_ERROR_LAUNCH_FAILED;
        }
        return map_bs_err(st);
    }
    return BS_CUDA_SUCCESS;
}

static int flush_all_streams_locked(int sync_after) {
    for (size_t i = 0; i < g_batch_count; ++i) {
        if (g_batches[i].op_count > 0) {
            int err = flush_batch_locked(&g_batches[i], 0);
            if (err != BS_CUDA_SUCCESS) return err;
        }
    }
    if (sync_after) {
        uint32_t st = BS_ERR_IO;
        if (bs_ipc_call(&g_ipc, BS_CMD_DEVICE_SYNC, NULL, 0, &st, NULL, NULL, NULL) != 0) {
            return BS_CUDA_ERROR_LAUNCH_FAILED;
        }
        return map_bs_err(st);
    }
    return BS_CUDA_SUCCESS;
}

/* Raw LZ4 block decompressor matching CUDA fatbin 0x2000 payload encoding */
static int lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        uint8_t tok = src[ip++];
        size_t lit = tok >> 4;
        if (lit == 15) {
            while (ip < src_len) {
                uint8_t b = src[ip++];
                lit += b;
                if (b != 255) break;
            }
        }
        if (ip + lit > src_len || op + lit > dst_cap) return -1;
        memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip >= src_len || op >= dst_cap) break;

        if (ip + 2 > src_len) return -1;
        size_t off = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (off == 0 || off > op) return -1;

        size_t mlen = (size_t)(tok & 0xF) + 4;
        if ((tok & 0xF) == 15) {
            while (ip < src_len) {
                uint8_t b = src[ip++];
                mlen += b;
                if (b != 255) break;
            }
        }
        if (op + mlen > dst_cap) return -1;
        for (size_t k = 0; k < mlen; ++k) {
            dst[op] = dst[op - off];
            op++;
        }
    }
    *out_len = op;
    return 0;
}

static uint32_t parse_ptx_type_size(const char *s, uint32_t *out_align) {
    while (*s && isspace((unsigned char)*s)) s++;
    uint32_t align = 0;
    for (;;) {
        if (strncmp(s, ".align", 6) == 0 && isspace((unsigned char)s[6])) {
            s += 6;
            while (*s && isspace((unsigned char)*s)) s++;
            align = (uint32_t)strtoul(s, (char **)&s, 10);
            while (*s && isspace((unsigned char)*s)) s++;
        } else if (strncmp(s, ".ptr", 4) == 0 && isspace((unsigned char)s[4])) {
            s += 4;
            while (*s && isspace((unsigned char)*s)) s++;
        } else if (strncmp(s, ".global", 7) == 0 || strncmp(s, ".shared", 7) == 0 ||
                   strncmp(s, ".const", 6) == 0 || strncmp(s, ".local", 6) == 0) {
            while (*s && !isspace((unsigned char)*s)) s++;
            while (*s && isspace((unsigned char)*s)) s++;
        } else {
            break;
        }
    }
    uint32_t elem_sz = 4;
    if (strncmp(s, ".u8", 3) == 0 || strncmp(s, ".s8", 3) == 0 || strncmp(s, ".b8", 3) == 0) elem_sz = 1;
    else if (strncmp(s, ".u16", 4) == 0 || strncmp(s, ".s16", 4) == 0 || strncmp(s, ".b16", 4) == 0 || strncmp(s, ".f16", 4) == 0) elem_sz = 2;
    else if (strncmp(s, ".u32", 4) == 0 || strncmp(s, ".s32", 4) == 0 || strncmp(s, ".b32", 4) == 0 || strncmp(s, ".f32", 4) == 0) elem_sz = 4;
    else if (strncmp(s, ".u64", 4) == 0 || strncmp(s, ".s64", 4) == 0 || strncmp(s, ".b64", 4) == 0 || strncmp(s, ".f64", 4) == 0) elem_sz = 8;
    else if (strncmp(s, ".pred", 5) == 0) elem_sz = 1;
    if (strncmp(s, ".f16x2", 6) == 0) elem_sz = 4;

    uint32_t count = 1;
    const char *br = strchr(s, '[');
    if (br) {
        count = (uint32_t)strtoul(br + 1, NULL, 10);
        if (count == 0) count = 1;
    }
    if (align == 0) align = elem_sz;
    if (out_align) *out_align = align;
    return elem_sz * count;
}

static void parse_kernel_params(const char *lp, const char *rp, KernelRec *k) {
    uint32_t off = 0;
    uint32_t cap = 16;
    k->params = (ParamLayout *)calloc(cap, sizeof(ParamLayout));
    k->param_count = 0;

    const char *cur = lp + 1;
    while (cur < rp) {
        const char *ps = memmem(cur, (size_t)(rp - cur), ".param", 6);
        if (!ps) break;
        const char *comma = memchr(ps, ',', (size_t)(rp - ps));
        const char *item_end = comma ? comma : rp;
        size_t ilen = (size_t)(item_end - (ps + 6));
        char *item = (char *)malloc(ilen + 1);
        memcpy(item, ps + 6, ilen);
        item[ilen] = '\0';

        uint32_t al = 1;
        uint32_t sz = parse_ptx_type_size(item, &al);
        free(item);

        off = align_up_u32(off, al);
        if (k->param_count == cap) {
            cap *= 2;
            k->params = (ParamLayout *)realloc(k->params, cap * sizeof(ParamLayout));
        }
        k->params[k->param_count].offset = off;
        k->params[k->param_count].size = sz;
        k->params[k->param_count].can_be_ptr = (sz == 8) ? 1 : 0;
        k->param_count++;
        off += sz;
        cur = comma ? (comma + 1) : rp;
    }
}

/* Scan each module once. Keep the Wine bridge's eight-byte pointer heuristic
 * even for arguments that PTX declares as plain integers. */
static void parse_module_params(const char *ptx, ModuleRec *mod) {
    size_t remaining = mod->kernel_count;
    const char *p = ptx;
    while (remaining && (p = strstr(p, ".entry")) != NULL) {
        p += 6;
        if (!isspace((unsigned char)*p)) continue;
        while (isspace((unsigned char)*p)) ++p;
        for (size_t i = 0; i < mod->kernel_count; ++i) {
            KernelRec *k = &mod->kernels[i];
            if (!k->name || k->params) continue;
            size_t len = strlen(k->name);
            if (strncmp(p, k->name, len) != 0 ||
                !(isspace((unsigned char)p[len]) || p[len] == '(')) continue;
            const char *lp = strchr(p + len, '(');
            const char *rp = lp ? strchr(lp, ')') : NULL;
            if (!rp) return;
            parse_kernel_params(lp, rp, k);
            --remaining;
            break;
        }
    }
}

/* ---- Unixlib Operation Implementations ---- */

static void reset_arrays_locked(void);

static int unix_init(void *args) {
    CudartInitArgs *a = (CudartInitArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err == BS_CUDA_SUCCESS) {
        a->total_global_mem = g_init_resp.total_unified_mem_bytes;
        a->free_global_mem = g_init_resp.free_unified_mem_bytes;
        a->max_threadgroup_mem = g_init_resp.max_threadgroup_mem_bytes;
        a->max_threads_per_block = g_init_resp.max_threads_per_threadgroup;
        a->simd_width = g_init_resp.simd_width ? g_init_resp.simd_width : 32;
        a->mp_count = g_init_resp.gpu_core_count ? g_init_resp.gpu_core_count : 10u;
        a->supports_metal3 = g_init_resp.supports_metal3;
        snprintf(a->device_name, sizeof(a->device_name), "%s", g_init_resp.device_name);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int release_engine_slab_locked(uint64_t slab_id) {
    BsShmFreeReq req = { slab_id };
    uint32_t status = BS_ERR_IO;
    if (bs_ipc_call(&g_ipc, BS_CMD_SHM_FREE, &req, sizeof(req), &status, NULL, NULL, NULL) != 0)
        return BS_CUDA_ERROR_UNKNOWN;
    return status == BS_ERR_NOT_FOUND ? BS_CUDA_SUCCESS : map_bs_err(status);
}

static void unmap_slab(SlabInfo *slab) {
    munmap(slab->cpu_base, (size_t)slab->size_bytes);
    free(slab->frees);
    memset(slab, 0, sizeof(*slab));
}

/* g_lock serializes all calls on this socket. A live idle connection has
 * no bytes to read. Check for an EOF even before the next IPC call. */
static bool connection_live_locked(uint64_t generation) {
    if (g_ipc.fd < 0 || generation != g_ipc.generation) return false;
    char byte;
    return recv(g_ipc.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK);
}

static bool memory_under_pressure(void) {
#ifdef __APPLE__
    int level = 0;
    size_t len = sizeof(level);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &len, NULL, 0) == 0)
        return level > 1; /* warning or critical */
#endif
    return false;
}

static int evict_cached_slab_locked(void) {
    if (g_cached_slab == SIZE_MAX) return BS_CUDA_SUCCESS;
    SlabInfo *s = &g_slabs[g_cached_slab];
    if (s->generation == g_ipc.generation && g_ipc.fd >= 0) {
        int err = release_engine_slab_locked(s->slab_id);
        if (err != BS_CUDA_SUCCESS && g_ipc.fd >= 0) return err;
    }
    unmap_slab(s);
    g_cached_slab = SIZE_MAX;
    return BS_CUDA_SUCCESS;
}

static void free_module_rec(ModuleRec *mod) {
    if (!mod) return;
    for (size_t k = 0; k < mod->kernel_count; ++k) {
        free(mod->kernels[k].name);
        free(mod->kernels[k].params);
    }
    free(mod->kernels);
    free(mod);
}

static void reset_client_state_locked(int reset_modules) {
    flush_all_streams_locked(1);
    reset_arrays_locked();
    if (g_ipc.fd >= 0) {
        BsClientResetReq rreq = { reset_modules ? 1u : 0u, 0u };
        bs_ipc_call(&g_ipc, BS_CMD_CLIENT_RESET, &rreq, sizeof(rreq), NULL, NULL, NULL, NULL);
    }
    for (size_t i = 0; i < g_slab_count; ++i) {
        SlabInfo *s = &g_slabs[i];
        if (!s->cpu_base) continue;
        unmap_slab(s);
    }
    g_cached_slab = SIZE_MAX;
    free(g_slabs); g_slabs = NULL; g_slab_count = g_slab_cap = 0;
    free(g_allocs); g_allocs = NULL; g_alloc_count = g_alloc_cap = 0;
    for (size_t i = 0; i < g_batch_count; ++i) free(g_batches[i].buf);
    free(g_batches); g_batches = NULL; g_batch_count = g_batch_cap = 0;
    free(g_host_regs); g_host_regs = NULL; g_host_reg_count = g_host_reg_cap = 0;
    memset(g_events, 0, sizeof(g_events));
    for (size_t i = 0; i < g_func_map_count; ++i) g_func_map[i]->attrs_generation = 0;
    if (reset_modules) {
        for (size_t i = 0; i < g_mod_count; ++i) {
            free_module_rec(g_modules[i]);
        }
        free(g_modules); g_modules = NULL; g_mod_count = g_mod_cap = 0;
        free(g_func_map); g_func_map = NULL; g_func_map_count = g_func_map_cap = 0;
        for (size_t i = 0; i < g_var_count; ++i) {
            free(g_vars[i].device_name);
        }
        free(g_vars); g_vars = NULL; g_var_count = g_var_cap = 0;
        pthread_mutex_lock(&g_ipc.lock);
        if (g_ipc.fd >= 0) {
            close(g_ipc.fd);
            g_ipc.fd = -1;
        }
        pthread_mutex_unlock(&g_ipc.lock);
    }
    g_initialized = 0;
}

static int unix_shutdown(void *args) {
    (void)args;
    pthread_mutex_lock(&g_lock);
    reset_client_state_locked(1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int slab_is_completely_free(const SlabInfo *s) {
    return s->cpu_base && s->free_count == 1 && s->frees[0].off == 0 && s->frees[0].len == s->size_bytes;
}

static int alloc_mem_locked(uint64_t size, uint64_t *out_cpu, uint64_t *out_gpu) {
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) {
        if (out_cpu) *out_cpu = 0;
        if (out_gpu) *out_gpu = 0;
        return err;
    }

    if (size > UINT64_MAX - (BAMBUSCAN_PAGE_SIZE - 1)) return BS_CUDA_ERROR_MEMORY_ALLOCATION;
    uint64_t sz = size ? align_up_u64(size, ALLOC_ALIGN) : ALLOC_ALIGN;
    int dedicated = (sz > (DEFAULT_ARENA_SLAB_BYTES / 2ull));
    size_t found_slab = SIZE_MAX;
    size_t range = 0;

    if (g_cached_slab != SIZE_MAX) {
        SlabInfo *cached = &g_slabs[g_cached_slab];
        bool expired = time(NULL) - g_cached_at >= 5;
        if (expired || cached->generation != g_ipc.generation || g_ipc.fd < 0) {
            err = evict_cached_slab_locked();
            if (err != BS_CUDA_SUCCESS) return err;
        } else if (dedicated && cached->size_bytes == align_up_u64(sz, BAMBUSCAN_PAGE_SIZE) &&
                   !memory_under_pressure() && connection_live_locked(cached->generation)) {
            found_slab = g_cached_slab;
            g_cached_slab = SIZE_MAX;
        }
    }
    if (!dedicated) {
        for (size_t i = 0; i < g_slab_count; ++i) {
            SlabInfo *s = &g_slabs[i];
            if (s->dedicated) continue;
            if (s->generation != g_ipc.generation || g_ipc.fd < 0) {
                if (slab_is_completely_free(s)) unmap_slab(s);
                continue;
            }
            for (size_t j = 0; j < s->free_count; ++j) {
                if (s->frees[j].len >= sz) {
                    found_slab = i;
                    range = j;
                    break;
                }
            }
            if (found_slab != SIZE_MAX) break;
        }
    }

    if (found_slab == SIZE_MAX) {
        /* Reclaim idle memory before asking Metal for another mapping. */
        err = evict_cached_slab_locked();
        if (err == BS_CUDA_SUCCESS) err = alloc_new_slab_locked(sz, dedicated, &found_slab);
        if (err != BS_CUDA_SUCCESS) return err;
    }

    SlabInfo *s = &g_slabs[found_slab];
    uint64_t found_off = 0;
    if (!dedicated) {
        FreeRange *r = &s->frees[range];
        found_off = r->off;
        r->off += sz;
        r->len -= sz;
        if (!r->len) {
            memmove(r, r + 1, (s->free_count - range - 1) * sizeof(*r));
            --s->free_count;
        }
    }
    uint64_t cpu_ptr = (uint64_t)(uintptr_t)(s->cpu_base + found_off);
    uint64_t gpu_va = s->gpu_va + found_off;

    if (g_alloc_count == g_alloc_cap) {
        size_t nc = g_alloc_cap ? g_alloc_cap * 2 : 64;
        g_allocs = (AllocRec *)realloc(g_allocs, nc * sizeof(AllocRec));
        g_alloc_cap = nc;
    }
    g_allocs[g_alloc_count++] = (AllocRec){ cpu_ptr, gpu_va, sz, size, found_slab, found_off };
    if (out_cpu) *out_cpu = cpu_ptr;
    if (out_gpu) *out_gpu = gpu_va;
    return BS_CUDA_SUCCESS;
}

/* Caller holds g_lock across the successful device sync and this release. */
static int free_synced_mem_locked(uint64_t ptr) {
    for (size_t i = 0; i < g_alloc_count; ++i) {
        if (g_allocs[i].cpu_ptr == ptr || g_allocs[i].gpu_va == ptr) {
            SlabInfo *s = &g_slabs[g_allocs[i].slab_idx];
            if (s->dedicated) {
                if (s->generation == g_ipc.generation) {
                    int err = evict_cached_slab_locked();
                    if (err != BS_CUDA_SUCCESS) return err;
                }
                /* Eviction can reconnect. The old engine owns all its slab IDs. */
                if (s->generation != g_ipc.generation || g_ipc.fd < 0) {
                    unmap_slab(s);
                } else if (s->size_bytes <= MAX_CACHED_SLAB_BYTES && !memory_under_pressure()) {
                    g_cached_slab = g_allocs[i].slab_idx;
                    g_cached_at = time(NULL);
                } else {
                    int err = release_engine_slab_locked(s->slab_id);
                    if (err != BS_CUDA_SUCCESS) return err;
                    unmap_slab(s);
                }
                g_allocs[i] = g_allocs[--g_alloc_count];
            } else {
                slab_add_free_range(s, g_allocs[i].off, g_allocs[i].size_bytes);
                g_allocs[i] = g_allocs[--g_alloc_count];
                if (slab_is_completely_free(s)) {
                    if (s->generation != g_ipc.generation) {
                        unmap_slab(s);
                        return BS_CUDA_SUCCESS;
                    }
                    size_t empty_arenas = 0;
                    for (size_t k = 0; k < g_slab_count; ++k) {
                        if (g_slabs[k].generation == g_ipc.generation &&
                            !g_slabs[k].dedicated && slab_is_completely_free(&g_slabs[k])) {
                            empty_arenas++;
                        }
                    }
                    /* Keep 1 warm arena slab; release surplus empty slabs back to Metal/OS. */
                    if (empty_arenas > 1 && release_engine_slab_locked(s->slab_id) == BS_CUDA_SUCCESS) {
                        unmap_slab(s);
                    }
                }
            }
            return BS_CUDA_SUCCESS;
        }
    }
    return BS_CUDA_ERROR_INVALID_VALUE;
}

static int free_mem_locked(uint64_t ptr) {
    if (!ptr) return BS_CUDA_SUCCESS;
    int err = flush_all_streams_locked(1);
    return err == BS_CUDA_SUCCESS ? free_synced_mem_locked(ptr) : err;
}

static int unix_alloc(void *args) {
    CudartAllocArgs *a = (CudartAllocArgs *)args;
    pthread_mutex_lock(&g_lock);
    uint64_t cpu_ptr = 0;
    a->cuda_err = alloc_mem_locked(a->size_bytes, &cpu_ptr, NULL);
    a->ptr = cpu_ptr;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_free(void *args) {
    CudartFreeArgs *a = (CudartFreeArgs *)args;
    if (!a->ptr) { a->cuda_err = BS_CUDA_SUCCESS; return 0; }
    pthread_mutex_lock(&g_lock);
    a->cuda_err = free_mem_locked(a->ptr);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_memcpy(void *args) {
    CudartMemcpyArgs *a = (CudartMemcpyArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }
    if (a->count_bytes == 0) { a->cuda_err = BS_CUDA_SUCCESS; pthread_mutex_unlock(&g_lock); return 0; }

    int dst_dev = 0, src_dev = 0;
    uint64_t dst_gpu = ptr_to_gpu_va(a->dst, &dst_dev);
    uint64_t src_gpu = ptr_to_gpu_va(a->src, &src_dev);

    if (a->is_async && dst_dev && src_dev) {
        StreamBatch *sb = get_or_create_batch_locked(a->stream_handle);
        batch_ensure_space(sb, sizeof(BsBatchMemcpyOp));
        BsBatchMemcpyOp op;
        memset(&op, 0, sizeof(op));
        op.kind = BS_BATCH_OP_MEMCPY;
        op.dst_gpu_va = dst_gpu;
        op.src_gpu_va = src_gpu;
        op.count_bytes = a->count_bytes;
        memcpy(sb->buf + sb->len, &op, sizeof(op));
        sb->len += sizeof(op);
        sb->op_count++;
        if (sb->op_count >= BATCH_MAX_OPS || sb->len >= BATCH_MAX_BYTES) {
            err = flush_batch_locked(sb, 0);
        }
        a->cuda_err = err;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    /* Host involvement or synchronous memcpy: sync pending GPU ops on stream (or all streams if sync) */
    err = a->is_async ? flush_stream_locked(a->stream_handle, 1) : flush_all_streams_locked(1);
    if (err == BS_CUDA_SUCCESS) {
        void *d_cpu = (void *)(uintptr_t)ptr_to_cpu_ptr(a->dst, NULL);
        const void *s_cpu = (const void *)(uintptr_t)ptr_to_cpu_ptr(a->src, NULL);
        memmove(d_cpu, s_cpu, (size_t)a->count_bytes);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
 * See packaging/S1_HELPER_NOTICE.txt.
 * Check translated CPU ranges because different handles can alias. Overlap
 * requires the original top-to-bottom order even when both pitches are dense. */
static inline size_t contiguous_2d_bytes(uintptr_t dst, uint64_t dpitch,
                                         uintptr_t src, uint64_t spitch,
                                         uint64_t width, uint64_t rows) {
    if (width > 512) return 0;
    if (!dst || !src || !width || rows < 2 || dpitch != width || spitch != width ||
        rows > SIZE_MAX / width) return 0;
    size_t bytes = (size_t)(width * rows);
    if (bytes > UINTPTR_MAX - dst || bytes > UINTPTR_MAX - src) return 0;
    uintptr_t distance = dst > src ? dst - src : src - dst;
    return distance >= bytes ? bytes : 0;
}

static inline void copy_2d_rows(uint8_t *dst, uint64_t dpitch,
                                const uint8_t *src, uint64_t spitch,
                                uint64_t width, uint64_t rows) {
    size_t bytes = contiguous_2d_bytes((uintptr_t)dst, dpitch, (uintptr_t)src, spitch, width, rows);
    if (bytes) {
        memmove(dst, src, bytes);
        return;
    }
    for (uint64_t r = 0; r < rows; ++r) {
        memmove(dst + r * dpitch, src + r * spitch, (size_t)width);
    }
}

static int unix_memcpy_2d(void *args) {
    CudartMemcpy2DArgs *a = (CudartMemcpy2DArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = a->is_async ? flush_stream_locked(a->stream_handle, 1) : flush_all_streams_locked(1);
    if (err == BS_CUDA_SUCCESS && a->width_bytes > 0 && a->height > 0) {
        uint8_t *d = (uint8_t *)(uintptr_t)ptr_to_cpu_ptr(a->dst, NULL);
        const uint8_t *s = (const uint8_t *)(uintptr_t)ptr_to_cpu_ptr(a->src, NULL);
        copy_2d_rows(d, a->dpitch, s, a->spitch, a->width_bytes, a->height);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int fill_shared_memory_locked(uint64_t gpu, CudartMemsetArgs *a) {
    for (size_t i = 0; i < g_alloc_count; ++i) {
        const AllocRec *alloc = &g_allocs[i];
        uint64_t offset = gpu - alloc->gpu_va;
        if (offset >= alloc->requested_bytes) continue;
        if (a->count_bytes > alloc->requested_bytes - offset) return BS_CUDA_ERROR_INVALID_VALUE;

        /* Even an empty batch can have outstanding submissions in Metal. */
        int err = flush_stream_locked(a->stream_handle, 1);
        if (err != BS_CUDA_SUCCESS) return err;
        if (g_slabs[alloc->slab_idx].generation != g_ipc.generation) return BS_CUDA_ERROR_LAUNCH_FAILED;
        memset((void *)(uintptr_t)(alloc->cpu_ptr + offset), a->value & 0xff, (size_t)a->count_bytes);
        return BS_CUDA_SUCCESS;
    }
    return BS_CUDA_ERROR_INVALID_VALUE;
}

static int unix_memset(void *args) {
    CudartMemsetArgs *a = (CudartMemsetArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }
    if (a->count_bytes == 0) { a->cuda_err = BS_CUDA_SUCCESS; pthread_mutex_unlock(&g_lock); return 0; }

    int is_dev = 0;
    uint64_t dst_gpu = ptr_to_gpu_va(a->dst, &is_dev);
    if (is_dev) {
        StreamBatch *sb = get_or_create_batch_locked(a->stream_handle);
        if (!a->is_async && !sb->op_count && a->count_bytes <= CPU_FILL_MAX_BYTES) {
            a->cuda_err = fill_shared_memory_locked(dst_gpu, a);
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        batch_ensure_space(sb, sizeof(BsBatchMemsetOp));
        BsBatchMemsetOp op;
        memset(&op, 0, sizeof(op));
        op.kind = BS_BATCH_OP_MEMSET;
        op.value = (uint32_t)(a->value & 0xFF);
        op.dst_gpu_va = dst_gpu;
        op.count_bytes = a->count_bytes;
        memcpy(sb->buf + sb->len, &op, sizeof(op));
        sb->len += sizeof(op);
        sb->op_count++;
        if (!a->is_async) {
            err = flush_batch_locked(sb, 1);
        } else if (sb->op_count >= BATCH_MAX_OPS || sb->len >= BATCH_MAX_BYTES) {
            err = flush_batch_locked(sb, 0);
        }
    } else {
        SlabInfo *idle = g_cached_slab == SIZE_MAX ? NULL : &g_slabs[g_cached_slab];
        if (idle && (a->dst - (uintptr_t)idle->cpu_base < idle->size_bytes ||
                     a->dst - idle->gpu_va < idle->size_bytes)) {
            err = BS_CUDA_ERROR_INVALID_VALUE;
        } else {
            memset((void *)(uintptr_t)a->dst, a->value & 0xFF, (size_t)a->count_bytes);
        }
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_mem_info(void *args) {
    CudartMemInfoArgs *a = (CudartMemInfoArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err == BS_CUDA_SUCCESS) err = evict_cached_slab_locked();
    if (err == BS_CUDA_SUCCESS) {
        uint32_t st = BS_ERR_IO;
        void *resp = NULL;
        uint32_t rlen = 0;
        if (bs_ipc_call(&g_ipc, BS_CMD_INIT, NULL, 0, &st, &resp, &rlen, NULL) == 0 &&
            st == BS_OK && resp && rlen >= sizeof(BsInitResp)) {
            BsInitResp ir;
            memcpy(&ir, resp, sizeof(ir));
            a->free_bytes = ir.free_unified_mem_bytes;
            a->total_bytes = ir.total_unified_mem_bytes;
        } else {
            a->free_bytes = g_init_resp.free_unified_mem_bytes;
            a->total_bytes = g_init_resp.total_unified_mem_bytes;
        }
        free(resp);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_register_fatbin(void *args) {
    CudartRegisterFatbinArgs *a = (CudartRegisterFatbinArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) {
        a->cuda_err = err;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    const uint8_t *raw = (const uint8_t *)(uintptr_t)a->fat_cubin_ptr;
    const uint8_t *fat_hdr = NULL;
    if (raw) {
        uint32_t m0 = 0;
        memcpy(&m0, raw, 4);
        if (m0 == 0x466243b1u) { /* __fatBinC_Wrapper_t */
            const uint8_t *data_ptr = NULL;
            memcpy(&data_ptr, raw + 8, 8);
            fat_hdr = data_ptr;
        } else if (m0 == 0xba55ed50u) {
            fat_hdr = raw;
        }
    }

    /* Extract best PTX entry from fatbin */
    uint32_t best_arch = 0;
    char *best_ptx = NULL;
    size_t best_ptx_len = 0;

    if (fat_hdr) {
        uint32_t fmagic = 0;
        memcpy(&fmagic, fat_hdr, 4);
        if (fmagic == 0xba55ed50u) {
            uint16_t hsz = 0;
            uint64_t tot = 0;
            memcpy(&hsz, fat_hdr + 6, 2);
            memcpy(&tot, fat_hdr + 8, 8);
            const uint8_t *cur = fat_hdr + hsz;
            const uint8_t *end = fat_hdr + hsz + tot;
            while (cur + 64 <= end) {
                uint16_t kind = 0;
                uint32_t ehsz = 0;
                uint64_t padded_sz = 0;
                uint32_t comp_sz = 0;
                uint32_t sm_arch = 0;
                uint64_t flags = 0;
                uint64_t uncomp_sz = 0;
                memcpy(&kind, cur + 0, 2);
                memcpy(&ehsz, cur + 4, 4);
                memcpy(&padded_sz, cur + 8, 8);
                memcpy(&comp_sz, cur + 16, 4);
                memcpy(&sm_arch, cur + 28, 4);
                memcpy(&flags, cur + 40, 8);
                memcpy(&uncomp_sz, cur + 56, 8);
                if (ehsz == 0 || cur + ehsz + padded_sz > end) break;
                if (kind == 1 && (!best_ptx || sm_arch >= best_arch)) {
                    const uint8_t *payload = cur + ehsz;
                    char *ptx_txt = NULL;
                    size_t ptx_len = 0;
                    if (flags & 0x2000ull) {
                        uint8_t *dec = (uint8_t *)malloc((size_t)uncomp_sz + 1);
                        size_t out_l = 0;
                        if (dec && lz4_decompress_block(payload, comp_sz ? comp_sz : (size_t)padded_sz, dec, (size_t)uncomp_sz, &out_l) == 0) {
                            dec[out_l] = '\0';
                            ptx_txt = (char *)dec;
                            ptx_len = out_l;
                        } else {
                            free(dec);
                        }
                    } else if ((flags & 0x1000ull) == 0) {
                        size_t plen = (size_t)padded_sz;
                        ptx_txt = (char *)malloc(plen + 1);
                        memcpy(ptx_txt, payload, plen);
                        ptx_txt[plen] = '\0';
                        ptx_len = strlen(ptx_txt);
                    }
                    if (ptx_txt) {
                        free(best_ptx);
                        best_ptx = ptx_txt;
                        best_ptx_len = ptx_len;
                        best_arch = sm_arch;
                    }
                }
                cur += ehsz + padded_sz;
            }
        } else if (strncmp((const char *)fat_hdr, ".version", 8) == 0 || strstr((const char *)fat_hdr, ".version ") != NULL) {
            best_ptx = strdup((const char *)fat_hdr);
            best_ptx_len = strlen(best_ptx);
            best_arch = 89;
        }
    }

    if (!best_ptx || best_ptx_len == 0) {
        free(best_ptx);
        a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    uint64_t mod_id = g_next_module_id++;
    uint32_t aligned_ptx = align_up_u32((uint32_t)(best_ptx_len + 1), 8);
    size_t req_sz = sizeof(BsRegisterModuleReq) + 8 + aligned_ptx;
    uint8_t *req_buf = (uint8_t *)calloc(1, req_sz);
    BsRegisterModuleReq *mreq = (BsRegisterModuleReq *)req_buf;
    mreq->module_id = mod_id;
    mreq->ptx_count = 1;
    uint32_t sm_val = best_arch ? best_arch : 89;
    uint32_t ptx_n = (uint32_t)(best_ptx_len + 1);
    memcpy(req_buf + sizeof(BsRegisterModuleReq), &sm_val, 4);
    memcpy(req_buf + sizeof(BsRegisterModuleReq) + 4, &ptx_n, 4);
    memcpy(req_buf + sizeof(BsRegisterModuleReq) + 8, best_ptx, ptx_n);

    uint32_t st = BS_ERR_IO;
    void *resp_raw = NULL;
    uint32_t rlen = 0;
    int rc = bs_ipc_call(&g_ipc, BS_CMD_REGISTER_MODULE, req_buf, (uint32_t)req_sz, &st, &resp_raw, &rlen, NULL);
    free(req_buf);
    if (rc != 0 || st != BS_OK || !resp_raw || rlen < sizeof(BsRegisterModuleResp)) {
        free(resp_raw);
        free(best_ptx);
        a->cuda_err = (rc != 0) ? BS_CUDA_ERROR_LAUNCH_FAILED : map_bs_err(st);
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    BsRegisterModuleResp mresp;
    memcpy(&mresp, resp_raw, sizeof(mresp));

    ModuleRec *mod = (ModuleRec *)calloc(1, sizeof(ModuleRec));
    mod->fatbin_handle = mod_id;
    mod->module_id = mod_id;
    mod->const_gpu_va = mresp.const_gpu_va;
    mod->const_size_bytes = mresp.const_size_bytes;
    mod->kernel_count = mresp.kernel_count;
    if (mod->kernel_count > 0) {
        mod->kernels = (KernelRec *)calloc(mod->kernel_count, sizeof(KernelRec));
    }

    size_t roff = sizeof(BsRegisterModuleResp);
    const uint8_t *rb = (const uint8_t *)resp_raw;
    for (size_t i = 0; i < mod->kernel_count; ++i) {
        if (roff + sizeof(BsKernelInfo) > rlen) break;
        BsKernelInfo ki;
        memcpy(&ki, rb + roff, sizeof(ki));
        roff += sizeof(ki);
        if (roff + ki.name_len > rlen) break;
        KernelRec *kr = &mod->kernels[i];
        kr->module_id = mod_id;
        kr->kernel_handle = ki.kernel_handle;
        kr->param_total_bytes = ki.param_total_bytes;
        kr->static_shared_bytes = ki.static_shared_bytes;
        kr->max_threads_per_block = ki.max_threads_per_block;
        kr->num_regs = ki.num_regs;
        kr->compile_ok = ki.compile_ok;
        kr->name = (char *)malloc(ki.name_len + 1);
        memcpy(kr->name, rb + roff, ki.name_len);
        kr->name[ki.name_len] = '\0';
        roff += align_up_u32(ki.name_len, 8);
    }
    parse_module_params(best_ptx, mod);
    free(best_ptx);
    free(resp_raw);

    if (g_mod_count == g_mod_cap) {
        size_t nc = g_mod_cap ? g_mod_cap * 2 : 16;
        g_modules = (ModuleRec **)realloc(g_modules, nc * sizeof(ModuleRec *));
        g_mod_cap = nc;
    }
    g_modules[g_mod_count++] = mod;
    a->fatbin_handle = mod_id;
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_unregister_fatbin(void *args) {
    CudartUnregisterFatbinArgs *a = (CudartUnregisterFatbinArgs *)args;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_mod_count; ++i) {
        if (g_modules[i]->fatbin_handle == a->fatbin_handle) {
            ModuleRec *mod = g_modules[i];
            uint64_t mid = mod->module_id;
            bs_ipc_call(&g_ipc, BS_CMD_UNREGISTER_MODULE, &mid, sizeof(mid), NULL, NULL, NULL, NULL);
            /* Remove any func_map entries referencing kernels in this module */
            size_t w = 0;
            for (size_t f = 0; f < g_func_map_count; ++f) {
                if (g_func_map[f]->module_id != mid) g_func_map[w++] = g_func_map[f];
            }
            g_func_map_count = w;
            /* Remove any registered symbol vars belonging to this module */
            size_t vw = 0;
            for (size_t v = 0; v < g_var_count; ++v) {
                if (g_vars[v].module_id == mid) {
                    free(g_vars[v].device_name);
                } else {
                    g_vars[vw++] = g_vars[v];
                }
            }
            g_var_count = vw;
            free_module_rec(mod);
            g_modules[i] = g_modules[--g_mod_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static KernelRec *lookup_kernel_by_host(uint64_t host_fun) {
    for (size_t i = 0; i < g_func_map_count; ++i) {
        if (g_func_map[i]->host_fun == host_fun) return g_func_map[i];
    }
    return NULL;
}

static int unix_register_func(void *args) {
    CudartRegisterFuncArgs *a = (CudartRegisterFuncArgs *)args;
    const char *dname = (const char *)(uintptr_t)a->device_name_ptr;
    if (!dname) { a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE; return 0; }
    pthread_mutex_lock(&g_lock);
    ModuleRec *mod = NULL;
    for (size_t i = 0; i < g_mod_count; ++i) {
        if (g_modules[i]->fatbin_handle == a->fatbin_handle) { mod = g_modules[i]; break; }
    }
    KernelRec *found = NULL;
    if (mod) {
        for (size_t k = 0; k < mod->kernel_count; ++k) {
            if (strcmp(mod->kernels[k].name, dname) == 0) {
                found = &mod->kernels[k];
                break;
            }
        }
    }
    if (!found) {
        CUDA_TRACE("register %s: not found in module\n", dname);
        a->cuda_err = BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (!found->compile_ok) CUDA_TRACE("register %s: Metal compile FAILED, launches will error\n", dname);
    found->host_fun = a->host_fun;
    found->attrs_generation = 0;
    int replaced = 0;
    for (size_t i = 0; i < g_func_map_count; ++i) {
        if (g_func_map[i]->host_fun == a->host_fun) { g_func_map[i] = found; replaced = 1; break; }
    }
    if (!replaced) {
        if (g_func_map_count == g_func_map_cap) {
            size_t nc = g_func_map_cap ? g_func_map_cap * 2 : 64;
            g_func_map = (KernelRec **)realloc(g_func_map, nc * sizeof(KernelRec *));
            g_func_map_cap = nc;
        }
        g_func_map[g_func_map_count++] = found;
    }
    a->cuda_err = found->compile_ok ? BS_CUDA_SUCCESS : BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_register_var(void *args) {
    CudartRegisterVarArgs *a = (CudartRegisterVarArgs *)args;
    const char *dname = (const char *)(uintptr_t)a->device_name_ptr;
    if (!dname) { a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE; return 0; }
    pthread_mutex_lock(&g_lock);
    uint64_t mod_id = a->fatbin_handle;
    for (size_t i = 0; i < g_var_count; ++i) {
        if (g_vars[i].host_var == a->host_var) {
            free(g_vars[i].device_name);
            g_vars[i].module_id = mod_id;
            g_vars[i].device_name = strdup(dname);
            g_vars[i].size_bytes = a->size_bytes;
            a->cuda_err = BS_CUDA_SUCCESS;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    if (g_var_count == g_var_cap) {
        size_t nc = g_var_cap ? g_var_cap * 2 : 64;
        g_vars = (VarRec *)realloc(g_vars, nc * sizeof(VarRec));
        g_var_cap = nc;
    }
    g_vars[g_var_count++] = (VarRec){ a->host_var, mod_id, strdup(dname), a->size_bytes };
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_memcpy_to_symbol(void *args) {
    CudartMemcpySymbolArgs *a = (CudartMemcpySymbolArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = a->is_async ? flush_stream_locked(a->stream_handle, 1) : flush_all_streams_locked(1);
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }

    VarRec *vr = NULL;
    for (size_t i = 0; i < g_var_count; ++i) {
        if (g_vars[i].host_var == a->symbol) { vr = &g_vars[i]; break; }
    }
    if (!vr && a->symbol) {
        /* Fallback: symbol might be a C-string symbol name */
        const char *sname = (const char *)(uintptr_t)a->symbol;
        for (size_t i = 0; i < g_var_count; ++i) {
            if (strcmp(g_vars[i].device_name, sname) == 0) { vr = &g_vars[i]; break; }
        }
    }
    if (!vr) {
        a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    uint32_t nlen = (uint32_t)(strlen(vr->device_name) + 1);
    uint32_t naligned = align_up_u32(nlen, 8);
    size_t rsz = sizeof(BsMemcpyToSymbolReq) + naligned + (size_t)a->count_bytes;
    uint8_t *rbuf = (uint8_t *)calloc(1, rsz);
    BsMemcpyToSymbolReq *req = (BsMemcpyToSymbolReq *)rbuf;
    req->module_id = vr->module_id;
    req->offset = a->offset;
    req->size_bytes = a->count_bytes;
    req->name_len = nlen;
    memcpy(rbuf + sizeof(BsMemcpyToSymbolReq), vr->device_name, nlen);
    const uint8_t *src_cpu = (const uint8_t *)(uintptr_t)ptr_to_cpu_ptr(a->src, NULL);
    memcpy(rbuf + sizeof(BsMemcpyToSymbolReq) + naligned, src_cpu, (size_t)a->count_bytes);

    /* If writing an 8-byte pointer inside an arena slab, translate to GPU VA cleanly */
    if (a->count_bytes == 8) {
        uint64_t val = 0;
        memcpy(&val, rbuf + sizeof(BsMemcpyToSymbolReq) + naligned, 8);
        int is_dev = 0;
        uint64_t gpu = ptr_to_gpu_va(val, &is_dev);
        if (is_dev) memcpy(rbuf + sizeof(BsMemcpyToSymbolReq) + naligned, &gpu, 8);
    }

    uint32_t st = BS_ERR_IO;
    int rc = bs_ipc_call(&g_ipc, BS_CMD_MEMCPY_TO_SYMBOL, rbuf, (uint32_t)rsz, &st, NULL, NULL, NULL);
    free(rbuf);
    a->cuda_err = (rc != 0) ? BS_CUDA_ERROR_LAUNCH_FAILED : map_bs_err(st);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_launch_kernel(void *args) {
    CudartLaunchArgs *a = (CudartLaunchArgs *)args;
    pthread_mutex_lock(&g_lock);
    KernelRec *kr = lookup_kernel_by_host(a->func);
    CUDA_TRACE("launch %s grid=%ux%ux%u block=%ux%ux%u smem=%llu stream=%#llx%s\n",
               kr ? kr->name : "<unregistered>", a->grid_x, a->grid_y, a->grid_z, a->block_x, a->block_y,
               a->block_z, (unsigned long long)a->shared_mem_bytes, (unsigned long long)a->stream_handle,
               kr && kr->compile_ok ? "" : "  -> cudaErrorInvalidDeviceFunction");
    if (!kr || !kr->compile_ok) {
        a->cuda_err = BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    uint32_t plen = kr->param_total_bytes;
    uint32_t paligned = align_up_u32(plen, 8);
    StreamBatch *sb = get_or_create_batch_locked(a->stream_handle);
    batch_ensure_space(sb, sizeof(BsBatchLaunchOp) + paligned);

    BsBatchLaunchOp op;
    memset(&op, 0, sizeof(op));
    op.kind = BS_BATCH_OP_LAUNCH;
    op.grid_x = a->grid_x ? a->grid_x : 1;
    op.grid_y = a->grid_y ? a->grid_y : 1;
    op.grid_z = a->grid_z ? a->grid_z : 1;
    op.block_x = a->block_x ? a->block_x : 1;
    op.block_y = a->block_y ? a->block_y : 1;
    op.block_z = a->block_z ? a->block_z : 1;
    op.shared_mem_bytes = (uint32_t)a->shared_mem_bytes;
    op.kernel_handle = kr->kernel_handle;
    op.param_bytes_len = plen;
    op.arg_count = kr->param_count;

    memcpy(sb->buf + sb->len, &op, sizeof(op));
    sb->len += sizeof(op);

    uint8_t *pbuf = sb->buf + sb->len;
    if (paligned > 0) memset(pbuf, 0, paligned);

    void **kargs = (void **)(uintptr_t)a->args_ptr;
    if (kargs && kr->param_count > 0) {
        for (uint32_t i = 0; i < kr->param_count; ++i) {
            uint32_t off = kr->params[i].offset;
            uint32_t sz = kr->params[i].size;
            if (!kargs[i] || off + sz > plen) continue;
            memcpy(pbuf + off, kargs[i], sz);
            if (kr->params[i].can_be_ptr && sz == 8) {
                uint64_t val = 0;
                memcpy(&val, pbuf + off, 8);
                int is_dev = 0;
                uint64_t gpu = ptr_to_gpu_va(val, &is_dev);
                if (is_dev) memcpy(pbuf + off, &gpu, 8);
            }
        }
    }
    /* Surface handles also travel inside by-value structs, so look at every 8-byte slot */
    a->watch_hit = 0;
    for (uint32_t off = 0; a->watch_count && off + 8 <= plen; off += 8) {
        uint64_t val;
        memcpy(&val, pbuf + off, 8);
        for (uint32_t w = 0; w < a->watch_count && w < CUDART_MAX_WATCH_SURF; ++w) {
            if (val == a->watch_surf[w]) a->watch_hit |= 1u << w;
        }
    }
    if (a->watch_hit) CUDA_TRACE("  writes a mapped GL image (surface mask %#x)\n", a->watch_hit);
    sb->len += paligned;
    sb->op_count++;

    int err = BS_CUDA_SUCCESS;
    if (sb->op_count >= BATCH_MAX_OPS || sb->len >= BATCH_MAX_BYTES) {
        err = flush_batch_locked(sb, 0);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_func_get_attrs(void *args) {
    CudartFuncAttrsArgs *a = (CudartFuncAttrsArgs *)args;
    pthread_mutex_lock(&g_lock);
    KernelRec *kr = lookup_kernel_by_host(a->func);
    if (!kr) { a->cuda_err = BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION; pthread_mutex_unlock(&g_lock); return 0; }
    if (kr->attrs_generation && connection_live_locked(kr->attrs_generation)) {
        *a = kr->attrs;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    BsFuncAttrsReq req = { kr->kernel_handle };
    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_FUNC_GET_ATTRS, &req, sizeof(req), &st, &resp, &rlen, NULL) == 0 &&
        st == BS_OK && resp && rlen >= sizeof(BsFuncAttrsResp)) {
        BsFuncAttrsResp fr;
        memcpy(&fr, resp, sizeof(fr));
        a->shared_size_bytes = fr.shared_size_bytes;
        a->const_size_bytes = fr.const_size_bytes;
        a->local_size_bytes = fr.local_size_bytes;
        a->max_threads_per_block = (int32_t)fr.max_threads_per_block;
        a->num_regs = (int32_t)fr.num_regs;
        a->ptx_version = 840;
        a->binary_version = 89;
        a->max_dyn_shared_bytes = (int32_t)(g_init_resp.max_threadgroup_mem_bytes > fr.shared_size_bytes
            ? g_init_resp.max_threadgroup_mem_bytes - fr.shared_size_bytes : 0);
        a->cuda_err = BS_CUDA_SUCCESS;
        kr->attrs = *a;
        kr->attrs_generation = g_ipc.generation;
    } else {
        a->cuda_err = BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION;
    }
    free(resp);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_occupancy(void *args) {
    CudartOccupancyArgs *a = (CudartOccupancyArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }
    KernelRec *kr = lookup_kernel_by_host(a->func);
    int max_thr = kr && kr->max_threads_per_block ? (int)kr->max_threads_per_block : 1024;
    int bs = a->block_size > 0 ? a->block_size : max_thr;
    int blocks_by_threads = max_thr / bs;
    if (blocks_by_threads < 1) blocks_by_threads = 1;
    uint64_t total_smem = (kr ? kr->static_shared_bytes : 0) + a->dyn_smem_bytes;
    int blocks_by_smem = total_smem > 0
        ? (int)(g_init_resp.max_threadgroup_mem_bytes / total_smem)
        : 32;
    if (blocks_by_smem < 1) blocks_by_smem = 1;
    a->num_blocks = blocks_by_threads < blocks_by_smem ? blocks_by_threads : blocks_by_smem;
    if (a->num_blocks > 32) a->num_blocks = 32;
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_stream_create(void *args) {
    CudartStreamArgs *a = (CudartStreamArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }
    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_STREAM_CREATE, NULL, 0, &st, &resp, &rlen, NULL) == 0 &&
        st == BS_OK && resp && rlen >= sizeof(BsStreamCreateResp)) {
        BsStreamCreateResp sr;
        memcpy(&sr, resp, sizeof(sr));
        a->stream_handle = sr.stream_id;
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->cuda_err = map_bs_err(st);
    }
    free(resp);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_stream_destroy(void *args) {
    CudartStreamArgs *a = (CudartStreamArgs *)args;
    pthread_mutex_lock(&g_lock);
    flush_stream_locked(a->stream_handle, 0);
    for (size_t i = 0; i < g_batch_count; ++i) {
        if (g_batches[i].stream_id == a->stream_handle) {
            free(g_batches[i].buf);
            g_batches[i] = g_batches[--g_batch_count];
            break;
        }
    }
    BsStreamOpReq req = { a->stream_handle };
    uint32_t st = BS_ERR_IO;
    bs_ipc_call(&g_ipc, BS_CMD_STREAM_DESTROY, &req, sizeof(req), &st, NULL, NULL, NULL);
    a->cuda_err = map_bs_err(st);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_stream_sync(void *args) {
    CudartStreamArgs *a = (CudartStreamArgs *)args;
    pthread_mutex_lock(&g_lock);
    a->cuda_err = flush_stream_locked(a->stream_handle, 1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_device_sync(void *args) {
    CudartStreamArgs *a = (CudartStreamArgs *)args;
    pthread_mutex_lock(&g_lock);
    a->cuda_err = flush_all_streams_locked(1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_create(void *args) {
    CudartEventArgs *a = (CudartEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = ensure_engine_ready_locked();
    if (err != BS_CUDA_SUCCESS) { a->cuda_err = err; pthread_mutex_unlock(&g_lock); return 0; }
    BsEventCreateReq req = { a->flags, 0 };
    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_EVENT_CREATE, &req, sizeof(req), &st, &resp, &rlen, NULL) == 0 &&
        st == BS_OK && resp && rlen >= sizeof(BsEventCreateResp)) {
        BsEventCreateResp er;
        memcpy(&er, resp, sizeof(er));
        a->event_handle = er.event_id;
        *event_slot(er.event_id) = (EventSlot){er.event_id, g_ipc.generation, false};
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->cuda_err = map_bs_err(st);
    }
    free(resp);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_destroy(void *args) {
    CudartEventArgs *a = (CudartEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    EventSlot *slot = event_slot(a->event_handle);
    if (slot->id == a->event_handle) *slot = (EventSlot){0};
    BsEventOpReq req = { a->event_handle };
    uint32_t st = BS_ERR_IO;
    bs_ipc_call(&g_ipc, BS_CMD_EVENT_DESTROY, &req, sizeof(req), &st, NULL, NULL, NULL);
    a->cuda_err = map_bs_err(st);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_record(void *args) {
    CudartEventArgs *a = (CudartEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    EventSlot *slot = event_slot(a->event_handle);
    if (slot->id == a->event_handle) slot->complete = false;
    int err = flush_stream_locked(a->stream_handle, 0);
    if (err == BS_CUDA_SUCCESS) {
        BsEventRecordReq req = { a->event_handle, a->stream_handle };
        uint32_t st = BS_ERR_IO;
        if (bs_ipc_call(&g_ipc, BS_CMD_EVENT_RECORD, &req, sizeof(req), &st, NULL, NULL, NULL) != 0) {
            err = BS_CUDA_ERROR_LAUNCH_FAILED;
        } else {
            err = map_bs_err(st);
        }
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_sync(void *args) {
    CudartEventArgs *a = (CudartEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    flush_all_streams_locked(0);
    BsEventOpReq req = { a->event_handle };
    uint32_t st = BS_ERR_IO;
    int rc = bs_ipc_call(&g_ipc, BS_CMD_EVENT_SYNC, &req, sizeof(req), &st, NULL, NULL, NULL);
    a->cuda_err = (rc != 0) ? BS_CUDA_ERROR_LAUNCH_FAILED : map_bs_err(st);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_query(void *args) {
    CudartEventArgs *a = (CudartEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    EventSlot *slot = event_slot(a->event_handle);
    if (slot->id == a->event_handle && slot->complete && connection_live_locked(slot->generation)) {
        a->cuda_err = BS_CUDA_SUCCESS;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    BsEventOpReq req = { a->event_handle };
    uint32_t st = BS_ERR_IO;
    int rc = bs_ipc_call(&g_ipc, BS_CMD_EVENT_QUERY, &req, sizeof(req), &st, NULL, NULL, NULL);
    a->cuda_err = (rc != 0) ? BS_CUDA_ERROR_LAUNCH_FAILED : map_bs_err(st);
    if (slot->id == a->event_handle && slot->generation == g_ipc.generation)
        slot->complete = a->cuda_err == BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_event_elapsed(void *args) {
    CudartEventElapsedArgs *a = (CudartEventElapsedArgs *)args;
    pthread_mutex_lock(&g_lock);
    BsEventElapsedReq req = { a->start_event, a->end_event };
    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_EVENT_ELAPSED, &req, sizeof(req), &st, &resp, &rlen, NULL) == 0 &&
        st == BS_OK && resp && rlen >= sizeof(BsEventElapsedResp)) {
        BsEventElapsedResp er;
        memcpy(&er, resp, sizeof(er));
        a->elapsed_ms = er.elapsed_ms;
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->cuda_err = map_bs_err(st);
    }
    free(resp);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_stream_wait_event(void *args) {
    CudartStreamWaitEventArgs *a = (CudartStreamWaitEventArgs *)args;
    pthread_mutex_lock(&g_lock);
    int err = flush_stream_locked(a->stream_handle, 0);
    if (err == BS_CUDA_SUCCESS) {
        BsStreamWaitEventReq req = { a->stream_handle, a->event_handle, a->flags, 0 };
        uint32_t st = BS_ERR_IO;
        bs_ipc_call(&g_ipc, BS_CMD_STREAM_WAIT_EVENT, &req, sizeof(req), &st, NULL, NULL, NULL);
        err = map_bs_err(st);
    }
    a->cuda_err = err;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_device_reset(void *args) {
    (void)args;
    pthread_mutex_lock(&g_lock);
    reset_client_state_locked(0);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

typedef struct ArrayRec {
    uint64_t array_handle;
    uint64_t cpu_ptr;
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t pitch;
    uint32_t elem_bytes;
    uint32_t channels;
    uint32_t format_kind;
} ArrayRec;

static ArrayRec *g_arrays = NULL;
static size_t g_arr_count = 0, g_arr_cap = 0;
static uint64_t g_next_array_handle = 1;

static void reset_arrays_locked(void) {
    free(g_arrays);
    g_arrays = NULL;
    g_arr_count = 0;
    g_arr_cap = 0;
    g_next_array_handle = 1;
}

static ArrayRec *find_array(uint64_t handle) {
    for (size_t i = 0; i < g_arr_count; ++i) {
        if (g_arrays[i].array_handle == handle) return &g_arrays[i];
    }
    return NULL;
}

static int unix_array_alloc(void *args) {
    CudartArrayAllocArgs *a = (CudartArrayAllocArgs *)args;
    pthread_mutex_lock(&g_lock);
    uint32_t w = a->width ? a->width : 1u;
    uint32_t h = a->height ? a->height : 1u;
    uint32_t d = a->depth ? a->depth : 1u;
    uint32_t eb = a->elem_bytes ? a->elem_bytes : 4u;
    uint32_t ch = a->channels ? a->channels : 1u;
    uint32_t pitch = w * eb;
    uint64_t total_bytes = (uint64_t)pitch * h * d;
    if (total_bytes < eb) total_bytes = eb;

    uint64_t cpu_ptr = 0, gpu_va = 0;
    int err = alloc_mem_locked(total_bytes, &cpu_ptr, &gpu_va);
    if (err != BS_CUDA_SUCCESS) {
        a->array_handle = 0;
        a->cuda_err = err;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    memset((void *)(uintptr_t)cpu_ptr, 0, (size_t)total_bytes);

    if (g_arr_count == g_arr_cap) {
        size_t nc = g_arr_cap ? g_arr_cap * 2 : 16;
        g_arrays = (ArrayRec *)realloc(g_arrays, nc * sizeof(ArrayRec));
        g_arr_cap = nc;
    }
    ArrayRec ar;
    memset(&ar, 0, sizeof(ar));
    ar.array_handle = g_next_array_handle++;
    ar.cpu_ptr = cpu_ptr;
    ar.gpu_va = gpu_va;
    ar.size_bytes = total_bytes;
    ar.width = w;
    ar.height = h;
    ar.depth = d;
    ar.pitch = pitch;
    ar.elem_bytes = eb;
    ar.channels = ch;
    ar.format_kind = a->format_kind;
    g_arrays[g_arr_count++] = ar;

    a->array_handle = ar.array_handle;
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_array_free(void *args) {
    CudartArrayFreeArgs *a = (CudartArrayFreeArgs *)args;
    pthread_mutex_lock(&g_lock);
    a->cuda_err = BS_CUDA_SUCCESS;
    for (size_t i = 0; i < g_arr_count; ++i) {
        if (g_arrays[i].array_handle == a->array_handle) {
            a->cuda_err = free_mem_locked(g_arrays[i].cpu_ptr);
            if (a->cuda_err == BS_CUDA_SUCCESS) g_arrays[i] = g_arrays[--g_arr_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_memcpy_to_array(void *args) {
    CudartArrayCopyArgs *a = (CudartArrayCopyArgs *)args;
    pthread_mutex_lock(&g_lock);
    flush_all_streams_locked(1);
    ArrayRec *ar = find_array(a->dst_array);
    if (!ar) { a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE; pthread_mutex_unlock(&g_lock); return 0; }
    uint64_t sz = a->width_bytes;
    uint64_t pitch = ar->pitch ? (uint64_t)ar->pitch : 1ull;
    if (a->h_offset > ar->size_bytes / pitch ||
        a->w_offset > ar->size_bytes - a->h_offset * pitch ||
        sz > ar->size_bytes - (a->h_offset * pitch + a->w_offset)) {
        a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    uint64_t off = a->h_offset * ar->pitch + a->w_offset;
    if (sz > 0) {
        const void *scpu = (const void *)(uintptr_t)ptr_to_cpu_ptr(a->src_ptr, NULL);
        memmove((uint8_t *)(uintptr_t)ar->cpu_ptr + off, scpu, (size_t)sz);
    }
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_memcpy_2d_array(void *args) {
    CudartArrayCopyArgs *a = (CudartArrayCopyArgs *)args;
    pthread_mutex_lock(&g_lock);
    flush_all_streams_locked(1);
    ArrayRec *ar = find_array(a->dst_array);
    if (!ar) { a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE; pthread_mutex_unlock(&g_lock); return 0; }
    if (a->width_bytes == 0 || a->height == 0) {
        a->cuda_err = BS_CUDA_SUCCESS;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    uint64_t rows = a->height;
    uint64_t row_sz = a->width_bytes;
    uint64_t pitch = ar->pitch ? (uint64_t)ar->pitch : 1ull;
    uint64_t last_row = a->h_offset + rows - 1;
    if (last_row < a->h_offset ||
        last_row > ar->size_bytes / pitch ||
        a->w_offset > ar->size_bytes - last_row * pitch ||
        row_sz > ar->size_bytes - (last_row * pitch + a->w_offset)) {
        a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    const uint8_t *scpu = (const uint8_t *)(uintptr_t)ptr_to_cpu_ptr(a->src_ptr, NULL);
    uint64_t base_off = a->h_offset * ar->pitch + a->w_offset;
    uint8_t *dcpu = (uint8_t *)(uintptr_t)ar->cpu_ptr + base_off;
    copy_2d_rows(dcpu, ar->pitch, scpu, a->spitch, row_sz, rows);
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_array_get_info(void *args) {
    CudartArrayInfoArgs *a = (CudartArrayInfoArgs *)args;
    pthread_mutex_lock(&g_lock);
    ArrayRec *ar = find_array(a->array_handle);
    if (!ar) {
        a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    a->cpu_ptr = ar->cpu_ptr;
    a->gpu_va = ar->gpu_va;
    a->width = ar->width;
    a->height = ar->height;
    a->depth = ar->depth;
    a->pitch = ar->pitch;
    a->elem_bytes = ar->elem_bytes;
    a->channels = ar->channels;
    a->format_kind = ar->format_kind;
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_surface_create(void *args) {
    CudartSurfaceCreateArgs *a = (CudartSurfaceCreateArgs *)args;
    pthread_mutex_lock(&g_lock);
    ArrayRec *ar = find_array(a->array_handle);
    if (!ar) { a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE; pthread_mutex_unlock(&g_lock); return 0; }
    BsSurfaceDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.gpu_va = ar->gpu_va;
    desc.width = ar->width;
    desc.height = ar->height;
    desc.depth = ar->depth;
    desc.pitch_bytes = ar->pitch;
    desc.element_bytes = ar->elem_bytes;
    desc.channels = ar->channels;
    desc.format_kind = ar->format_kind;
    desc.dim = ar->depth > 1 ? 3u : (ar->height > 1 ? 2u : 1u);

    uint32_t st = BS_ERR_IO;
    void *resp = NULL;
    uint32_t rlen = 0;
    if (bs_ipc_call(&g_ipc, BS_CMD_SURFACE_CREATE, &desc, sizeof(desc), &st, &resp, &rlen, NULL) == 0 &&
        st == BS_OK && resp && rlen >= 8) {
        memcpy(&a->surf_handle, resp, 8);
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->cuda_err = BS_CUDA_ERROR_UNKNOWN;
    }
    free(resp);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_surface_destroy(void *args) {
    CudartSurfaceDestroyArgs *a = (CudartSurfaceDestroyArgs *)args;
    pthread_mutex_lock(&g_lock);
    uint64_t h = a->surf_handle;
    bs_ipc_call(&g_ipc, BS_CMD_SURFACE_DESTROY, &h, 8, NULL, NULL, NULL, NULL);
    a->cuda_err = BS_CUDA_SUCCESS;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_host_register(void *args) {
    CudartHostRegArgs *a = (CudartHostRegArgs *)args;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_host_reg_count; ++i) {
        if (g_host_regs[i].host_ptr == a->host_ptr) {
            a->cuda_err = BS_CUDA_ERROR_HOST_ALREADY_REGISTERED;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    /* Expose pinned/registered host memory directly by pairing with a Unified Memory shadow or direct ptr */
    uint64_t cpu_ptr = 0, gva = 0;
    int err = alloc_mem_locked(a->size_bytes, &cpu_ptr, &gva);
    if (err == BS_CUDA_SUCCESS) {
        memcpy((void *)(uintptr_t)cpu_ptr, (const void *)(uintptr_t)a->host_ptr, (size_t)a->size_bytes);
        if (g_host_reg_count == g_host_reg_cap) {
            size_t nc = g_host_reg_cap ? g_host_reg_cap * 2 : 16;
            g_host_regs = (HostRegRec *)realloc(g_host_regs, nc * sizeof(HostRegRec));
            g_host_reg_cap = nc;
        }
        g_host_regs[g_host_reg_count++] = (HostRegRec){ a->host_ptr, a->size_bytes, gva };
        a->dev_ptr = cpu_ptr;
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->cuda_err = err;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_host_unregister(void *args) {
    CudartHostRegArgs *a = (CudartHostRegArgs *)args;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_host_reg_count; ++i) {
        if (g_host_regs[i].host_ptr == a->host_ptr) {
            int err = flush_all_streams_locked(1);
            if (err != BS_CUDA_SUCCESS) {
                a->cuda_err = err;
                pthread_mutex_unlock(&g_lock);
                return 0;
            }
            uint64_t dev_cpu = ptr_to_cpu_ptr(g_host_regs[i].dev_ptr, NULL);
            memcpy((void *)(uintptr_t)g_host_regs[i].host_ptr, (const void *)(uintptr_t)dev_cpu, (size_t)g_host_regs[i].size_bytes);
            a->cuda_err = free_synced_mem_locked(dev_cpu);
            if (a->cuda_err == BS_CUDA_SUCCESS) g_host_regs[i] = g_host_regs[--g_host_reg_count];
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    a->cuda_err = BS_CUDA_ERROR_INVALID_VALUE;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int unix_host_get_devptr(void *args) {
    CudartHostRegArgs *a = (CudartHostRegArgs *)args;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_host_reg_count; ++i) {
        if (a->host_ptr >= g_host_regs[i].host_ptr &&
            a->host_ptr < g_host_regs[i].host_ptr + g_host_regs[i].size_bytes) {
            a->dev_ptr = g_host_regs[i].dev_ptr + (a->host_ptr - g_host_regs[i].host_ptr);
            a->cuda_err = BS_CUDA_SUCCESS;
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }
    if (find_slab_by_cpu(a->host_ptr, &a->dev_ptr)) {
        a->cuda_err = BS_CUDA_SUCCESS;
    } else {
        a->dev_ptr = a->host_ptr;
        a->cuda_err = BS_CUDA_SUCCESS;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

typedef int (*unixlib_entry_t)(void *args);

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_funcs[] = {
    [CUDART_UNIX_INIT]              = unix_init,
    [CUDART_UNIX_SHUTDOWN]          = unix_shutdown,
    [CUDART_UNIX_ALLOC]             = unix_alloc,
    [CUDART_UNIX_FREE]              = unix_free,
    [CUDART_UNIX_MEMCPY]            = unix_memcpy,
    [CUDART_UNIX_MEMCPY_2D]         = unix_memcpy_2d,
    [CUDART_UNIX_MEMSET]            = unix_memset,
    [CUDART_UNIX_MEM_INFO]          = unix_mem_info,
    [CUDART_UNIX_REGISTER_FATBIN]   = unix_register_fatbin,
    [CUDART_UNIX_UNREGISTER_FATBIN] = unix_unregister_fatbin,
    [CUDART_UNIX_REGISTER_FUNC]     = unix_register_func,
    [CUDART_UNIX_REGISTER_VAR]      = unix_register_var,
    [CUDART_UNIX_MEMCPY_TO_SYMBOL]  = unix_memcpy_to_symbol,
    [CUDART_UNIX_LAUNCH_KERNEL]     = unix_launch_kernel,
    [CUDART_UNIX_FUNC_GET_ATTRS]    = unix_func_get_attrs,
    [CUDART_UNIX_OCCUPANCY]         = unix_occupancy,
    [CUDART_UNIX_STREAM_CREATE]     = unix_stream_create,
    [CUDART_UNIX_STREAM_DESTROY]    = unix_stream_destroy,
    [CUDART_UNIX_STREAM_SYNC]       = unix_stream_sync,
    [CUDART_UNIX_DEVICE_SYNC]       = unix_device_sync,
    [CUDART_UNIX_EVENT_CREATE]      = unix_event_create,
    [CUDART_UNIX_EVENT_DESTROY]     = unix_event_destroy,
    [CUDART_UNIX_EVENT_RECORD]      = unix_event_record,
    [CUDART_UNIX_EVENT_SYNC]        = unix_event_sync,
    [CUDART_UNIX_EVENT_QUERY]       = unix_event_query,
    [CUDART_UNIX_EVENT_ELAPSED]     = unix_event_elapsed,
    [CUDART_UNIX_STREAM_WAIT_EVENT] = unix_stream_wait_event,
    [CUDART_UNIX_DEVICE_RESET]      = unix_device_reset,
    [CUDART_UNIX_ARRAY_ALLOC]       = unix_array_alloc,
    [CUDART_UNIX_ARRAY_FREE]        = unix_array_free,
    [CUDART_UNIX_MEMCPY_TO_ARRAY]   = unix_memcpy_to_array,
    [CUDART_UNIX_MEMCPY_2D_ARRAY]   = unix_memcpy_2d_array,
    [CUDART_UNIX_SURFACE_CREATE]    = unix_surface_create,
    [CUDART_UNIX_SURFACE_DESTROY]   = unix_surface_destroy,
    [CUDART_UNIX_HOST_REGISTER]     = unix_host_register,
    [CUDART_UNIX_HOST_UNREGISTER]   = unix_host_unregister,
    [CUDART_UNIX_HOST_GET_DEVPTR]   = unix_host_get_devptr,
    [CUDART_UNIX_DEVICE_WAIT_PTR_CHECK] = unix_device_sync,
    [CUDART_UNIX_ARRAY_GET_INFO]    = unix_array_get_info,
};
