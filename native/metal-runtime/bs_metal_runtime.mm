#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include "bs_metal_server.h"
#include "../../crates/ptx2msl/include/ptx2msl.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static uint64_t bs_align_up_64(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}

static double bs_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

static constexpr uint64_t bs_compile_budget(uint64_t phys_bytes) { return phys_bytes / 3; }

static uint32_t bs_query_gpu_core_count(void) {
    uint32_t cores = 10u;
    CFMutableDictionaryRef match = IOServiceMatching("AGXAccelerator");
    if (!match) return cores;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (svc) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("gpu-core-count"), kCFAllocatorDefault, 0);
        if (prop) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                int32_t val = 0;
                if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &val) && val > 0) {
                    cores = (uint32_t)val;
                }
            }
            CFRelease(prop);
        }
        IOObjectRelease(svc);
    }
    return cores;
}

static NSString *bs_cache_dir(void) {
    const char *env = getenv("BAMBUSCAN_METAL_CACHE");
    if (env && env[0]) {
        return [NSString stringWithUTF8String:env];
    }
    NSString *home = NSHomeDirectory();
    return [home stringByAppendingPathComponent:@"Library/Application Support/BambuScan/Cache/Metal"];
}

static std::string bs_sha256_hex(const uint8_t *data, size_t len, const char *extra1, const char *extra2) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, data, (CC_LONG)len);
    if (extra1) {
        CC_SHA256_Update(&ctx, extra1, (CC_LONG)strlen(extra1));
    }
    if (extra2) {
        CC_SHA256_Update(&ctx, extra2, (CC_LONG)strlen(extra2));
    }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[CC_SHA256_DIGEST_LENGTH * 2] = '\0';
    return std::string(hex);
}

static constexpr uint64_t kMaxRetainedSpillBytes = 4ull * 1024ull * 1024ull;

struct BsModuleKey {
    uint64_t client_id;
    uint64_t module_id;
    bool operator==(const BsModuleKey &o) const {
        return client_id == o.client_id && module_id == o.module_id;
    }
};

struct BsModuleKeyHash {
    size_t operator()(const BsModuleKey &k) const {
        return std::hash<uint64_t>{}(k.client_id) ^ (std::hash<uint64_t>{}(k.module_id) * 0x9e3779b97f4a7c15ull);
    }
};

struct BsSlab {
    uint64_t       slab_id;
    uint64_t       owner_client_id;
    int            fd;
    void          *cpu_ptr;
    uint64_t       size_bytes;
    uint64_t       gpu_va;
    id<MTLBuffer>  mtl_buf;
};

struct BsSymbol {
    std::string name;
    uint64_t    offset;
    uint64_t    size_bytes;
    uint32_t    space;
};

struct BsVisibleFnUnit {
    std::string     name;
    std::string     msl_source;
    id<MTLLibrary>  library;
    id<MTLFunction> bin_fn;
    bool            attempted;
    std::string     error;
};

struct BsCompileUnit {
    std::string    msl_source;
    id<MTLLibrary> library;
    bool           attempted;
    std::string    error;
};

struct BsKernel {
    uint64_t                    handle;
    uint64_t                    owner_client_id;
    uint64_t                    module_id;
    uint32_t                    unit_idx;
    std::string                 name;
    std::string                 msl_name;
    id<MTLComputePipelineState> pso;
    id<MTLVisibleFunctionTable> vft;
    std::vector<uint32_t>       reach_vis_fns;
    uint32_t                    param_total_bytes;
    uint32_t                    static_shared_bytes;
    uint32_t                    spilled_shared_bytes;
    uint32_t                    local_bytes;
    uint32_t                    max_threads_per_block;
    uint32_t                    uses_dyn_shared;
    uint32_t                    uses_surfaces;
    uint32_t                    uses_locks;
    uint32_t                    compile_ok;
};

struct BsModule {
    id<MTLLibrary>                   library;
    id<MTLBuffer>                    const_buf;
    uint64_t                         const_gpu_va;
    uint64_t                         const_size_bytes;
    std::string                      bin_archive_path;
    std::vector<BsVisibleFnUnit>     vis_fns;
    std::unordered_map<std::string, uint32_t> vis_fn_index;
    std::vector<BsCompileUnit>       units;
    std::unordered_map<std::string, BsSymbol> symbols;
    std::vector<uint64_t>            kernel_handles;
};

struct BsPrecompiledModule {
    id<MTLBuffer>                      const_buf;
    std::unordered_map<std::string, BsSymbol> symbols;
    std::vector<BsKernel>              kernels;
};

struct BsStream {
    uint64_t              stream_id;
    uint64_t              owner_client_id;
    id<MTLCommandQueue>   queue;
    id<MTLCommandBuffer>  last_cmd_buf;
    uint64_t              last_cmd_buf_tag = 0;
    __weak id<MTLCommandBuffer> detached_wait_buf;
};

struct BsEvent {
    uint64_t              event_id;
    uint64_t              owner_client_id;
    uint32_t              flags;
    id<MTLCommandBuffer>  recorded_cmd_buf;
    uint64_t              recorded_seq;
    double                fallback_wall_ms;
    double                gpu_start_time = 0.0;
    double                gpu_end_time = 0.0;
    uint64_t              cmd_buf_tag = 0;
    bool                  recorded;
};

struct BsArray {
    uint64_t      array_id;
    uint64_t      owner_client_id;
    uint64_t      slab_id;
    uint64_t      gpu_va;
    uint32_t      width;
    uint32_t      height;
    uint32_t      depth;
    uint32_t      pitch_bytes;
    uint32_t      element_bytes;
    uint32_t      channels;
    uint32_t      format_kind;
    id<MTLBuffer> mtl_buf;
};

struct BsSurface {
    uint64_t      handle; // equals desc_gpu_va
    uint64_t      owner_client_id;
    id<MTLBuffer> desc_buf;
};

struct BsMetalContext {
    pthread_mutex_t                           lock;
    id<MTLDevice>                             device;
    id<MTLCommandQueue>                       default_queue;
    id<MTLSharedEvent>                        shared_event;
    uint64_t                                  next_shared_event_val;
    uint64_t                                  next_cmd_buf_tag;
    id<MTLBuffer>                             locks_buf;
    id<MTLBuffer>                             dummy_const_buf;
    id<MTLBuffer>                             dummy_surfaces_buf;
    id<MTLBuffer>                             spill_smem_buf;
    id<MTLBuffer>                             spill_lmem_buf;
    uint64_t                                  next_slab_id;
    uint64_t                                  next_kernel_handle;
    uint64_t                                  next_stream_id;
    uint64_t                                  next_event_id;
    uint64_t                                  next_array_id;
    std::unordered_map<uint64_t, BsSlab>      slabs;
    std::unordered_map<BsModuleKey, BsModule, BsModuleKeyHash> modules;
    std::unordered_map<uint64_t, BsKernel>    kernels;
    std::unordered_map<std::string, BsPrecompiledModule> precompiled_modules;
    std::unordered_set<std::string>            precompiling_modules;
    pthread_cond_t                            precompile_cv;
    std::shared_mutex                         compile_lock;
    std::mutex                                compile_budget_lock;
    std::condition_variable                   compile_budget_cv;
    uint64_t                                  compile_budget;
    uint64_t                                  compile_memory_used = 0;
    long                                      compile_job_limit;
    long                                      compile_jobs_running = 0;
    bool                                      precompiled_only = false;
    std::unordered_map<uint64_t, BsStream>    streams;
    std::vector<id<MTLCommandQueue>>           free_stream_queues;
    std::unordered_map<uint64_t, BsEvent>     events;
    std::unordered_map<uint64_t, BsArray>     arrays;
    std::unordered_map<uint64_t, BsSurface>   surfaces;
    std::mutex                                keepwarm_lock;
    std::condition_variable                   keepwarm_cv;
    pthread_t                                 keepwarm_thread = nullptr;
    double                                    keepwarm_until_ms = 0;
    bool                                      keepwarm_stop = false;
};

// The GPU idles down between sync points: launch+sync after a 3 ms gap costs ~890 us cold vs ~165 us kept warm.
static void *bs_gpu_keepwarm(void *arg) {
    BsMetalContext *ctx = (BsMetalContext *)arg;
    pthread_setname_np("bs-gpu-keepwarm");
    @autoreleasepool {
        id<MTLCommandQueue> queue = [ctx->device newCommandQueue];
        id<MTLLibrary> lib = [ctx->device newLibraryWithSource:
            @"kernel void bs_keepwarm(device unsigned int *scratch [[buffer(0)]]) { *scratch = 1; }"
            options:nil error:nullptr];
        id<MTLFunction> fn = [lib newFunctionWithName:@"bs_keepwarm"];
        id<MTLComputePipelineState> pso = fn ? [ctx->device newComputePipelineStateWithFunction:fn error:nullptr] : nil;
        id<MTLBuffer> scratch = [ctx->device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModePrivate];
        if (!queue || !pso || !scratch) return nullptr;

        std::unique_lock<std::mutex> lock(ctx->keepwarm_lock);
        while (!ctx->keepwarm_stop) {
            if (bs_now_ms() >= ctx->keepwarm_until_ms) {
                ctx->keepwarm_cv.wait(lock);
                continue;
            }
            lock.unlock();
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:scratch offset:0 atIndex:0];
                [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            usleep(100);
            lock.lock();
        }
    }
    return nullptr;
}

static void bs_note_gpu_activity(BsMetalContext *ctx) {
    if (!ctx->keepwarm_thread) return;
    std::lock_guard<std::mutex> lock(ctx->keepwarm_lock);
    double now_ms = bs_now_ms();
    bool was_idle = now_ms >= ctx->keepwarm_until_ms;
    ctx->keepwarm_until_ms = now_ms + 100.0;
    if (was_idle) ctx->keepwarm_cv.notify_one();
}

static id<MTLCommandBuffer> bs_take_stream_wait_locked(BsStream &stream) {
    id<MTLCommandBuffer> cb = stream.last_cmd_buf;
    // Another client may already be waiting outside the lock on this queue.
    // A second sync must cover that work before touching shared memory too.
    if (!cb) return stream.detached_wait_buf;
    stream.detached_wait_buf = cb;
    stream.last_cmd_buf = nil;
    stream.last_cmd_buf_tag = 0;
    return cb;
}

static void bs_flush_stream_locked(BsStream &stream) {
    [stream.last_cmd_buf waitUntilCompleted];
    // A sync waiting outside ctx->lock took this buffer; bs_free_slab must not munmap under it.
    [stream.detached_wait_buf waitUntilCompleted];
    stream.last_cmd_buf = nil;
    stream.last_cmd_buf_tag = 0;
}

static void bs_retire_completed_event_locked(BsEvent &ev) {
    if (!ev.recorded_cmd_buf) return;
    MTLCommandBufferStatus st = ev.recorded_cmd_buf.status;
    if (st == MTLCommandBufferStatusCompleted || st == MTLCommandBufferStatusError) {
        ev.gpu_start_time = ev.recorded_cmd_buf.GPUStartTime;
        ev.gpu_end_time = ev.recorded_cmd_buf.GPUEndTime;
        ev.recorded_cmd_buf = nil;
    }
}

static void bs_retire_all_completed_events_locked(BsMetalContext *ctx) {
    for (auto &ekv : ctx->events) {
        bs_retire_completed_event_locked(ekv.second);
    }
}

static void bs_erase_module_locked(BsMetalContext *ctx, const BsModuleKey &key) {
    auto it = ctx->modules.find(key);
    if (it == ctx->modules.end()) return;
    for (uint64_t kh : it->second.kernel_handles) {
        ctx->kernels.erase(kh);
    }
    ctx->modules.erase(it);
}

static bool bs_find_buf_for_va(BsMetalContext *ctx, uint64_t va, id<MTLBuffer> __strong *out_buf, uint64_t *out_off) {
    for (const auto &kv : ctx->slabs) {
        const BsSlab &s = kv.second;
        if (va >= s.gpu_va && va < s.gpu_va + s.size_bytes) {
            *out_buf = s.mtl_buf;
            *out_off = va - s.gpu_va;
            return true;
        }
    }
    for (const auto &kv : ctx->arrays) {
        const BsArray &a = kv.second;
        uint64_t sz = a.mtl_buf.length;
        if (va >= a.gpu_va && va < a.gpu_va + sz) {
            *out_buf = a.mtl_buf;
            *out_off = va - a.gpu_va;
            return true;
        }
    }
    for (const auto &kv : ctx->modules) {
        const BsModule &m = kv.second;
        if (m.const_buf && va >= m.const_gpu_va && va < m.const_gpu_va + m.const_size_bytes) {
            *out_buf = m.const_buf;
            *out_off = va - m.const_gpu_va;
            return true;
        }
    }
    return false;
}

static bool bs_create_shm_slab(BsMetalContext *ctx, uint64_t req_size, BsSlab *out_slab, int *out_send_fd) {
    uint64_t aligned = bs_align_up_64(req_size == 0 ? BAMBUSCAN_PAGE_SIZE : req_size, BAMBUSCAN_PAGE_SIZE);
    uint64_t sid = ctx->next_slab_id++;

    char path[256];
    snprintf(path, sizeof(path), "/tmp/.bs_shm_%d_%llu.bin", getpid(), (unsigned long long)sid);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    unlink(path);

    if (ftruncate(fd, (off_t)aligned) != 0) {
        close(fd);
        return false;
    }
    void *ptr = mmap(NULL, (size_t)aligned, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return false;
    }

    id<MTLBuffer> buf = [ctx->device newBufferWithBytesNoCopy:ptr
                                                      length:(NSUInteger)aligned
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:nil];
    if (!buf) {
        munmap(ptr, (size_t)aligned);
        close(fd);
        return false;
    }

    int send_fd = dup(fd);
    if (send_fd < 0) {
        buf = nil;
        munmap(ptr, (size_t)aligned);
        close(fd);
        return false;
    }

    out_slab->slab_id = sid;
    out_slab->fd = fd;
    out_slab->cpu_ptr = ptr;
    out_slab->size_bytes = aligned;
    out_slab->gpu_va = buf.gpuAddress;
    out_slab->mtl_buf = buf;
    *out_send_fd = send_fd;
    return true;
}

static void bs_free_slab(BsSlab &s) {
    s.mtl_buf = nil;
    if (s.cpu_ptr && s.cpu_ptr != MAP_FAILED) {
        munmap(s.cpu_ptr, (size_t)s.size_bytes);
    }
    if (s.fd >= 0) {
        close(s.fd);
    }
}

extern "C" BsMetalContext *bs_metal_context_create(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return nullptr;
        dev.shouldMaximizeConcurrentCompilation = YES;
        BsMetalContext *ctx = new BsMetalContext();
        pthread_mutex_init(&ctx->lock, nullptr);
        pthread_cond_init(&ctx->precompile_cv, nullptr);
        ctx->device = dev;
        NSProcessInfo *process = [NSProcessInfo processInfo];
        const char *ram_gb = getenv("BAMBUSCAN_ASSUME_RAM_GB");  // testing only: simulate a smaller Mac
        ctx->compile_budget = bs_compile_budget(ram_gb ? (uint64_t)atoll(ram_gb) << 30 : process.physicalMemory);
        ctx->compile_job_limit = std::max<NSUInteger>(1,
            std::min(process.activeProcessorCount, dev.maximumConcurrentCompilationTaskCount));
        ctx->default_queue = [dev newCommandQueue];
        ctx->shared_event = [dev newSharedEvent];
        ctx->next_shared_event_val = 1;
        ctx->next_cmd_buf_tag = 1;
        ctx->locks_buf = [dev newBufferWithLength:(4096 * sizeof(uint32_t)) options:MTLResourceStorageModeShared];
        memset(ctx->locks_buf.contents, 0, ctx->locks_buf.length);
        ctx->dummy_const_buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(ctx->dummy_const_buf.contents, 0, 256);
        ctx->dummy_surfaces_buf = [dev newBufferWithLength:sizeof(BsSurfaceDesc) options:MTLResourceStorageModeShared];
        memset(ctx->dummy_surfaces_buf.contents, 0, sizeof(BsSurfaceDesc));
        ctx->spill_smem_buf = nil;
        ctx->spill_lmem_buf = nil;
        ctx->next_slab_id = 1;
        ctx->next_kernel_handle = 1;
        ctx->next_stream_id = 1;
        ctx->next_event_id = 1;
        ctx->next_array_id = 1;

        BsStream def_stream;
        def_stream.stream_id = 0;
        def_stream.owner_client_id = 0;
        def_stream.queue = ctx->default_queue;
        def_stream.last_cmd_buf = nil;
        def_stream.last_cmd_buf_tag = 0;
        ctx->streams[0] = def_stream;
        const char *keepwarm = getenv("BAMBUSCAN_GPU_KEEPWARM");
        if (!keepwarm || strcmp(keepwarm, "0") != 0) {
            if (pthread_create(&ctx->keepwarm_thread, nullptr, bs_gpu_keepwarm, ctx) != 0) {
                ctx->keepwarm_thread = nullptr;
            }
        }
        return ctx;
    }
}

extern "C" void bs_metal_context_destroy(BsMetalContext *ctx) {
    if (!ctx) return;
    @autoreleasepool {
        if (ctx->keepwarm_thread) {
            {
                std::lock_guard<std::mutex> lock(ctx->keepwarm_lock);
                ctx->keepwarm_stop = true;
            }
            ctx->keepwarm_cv.notify_one();
            pthread_join(ctx->keepwarm_thread, nullptr);
        }
        pthread_mutex_lock(&ctx->lock);
        for (auto &kv : ctx->streams) {
            bs_flush_stream_locked(kv.second);
        }
        for (auto &kv : ctx->slabs) {
            bs_free_slab(kv.second);
        }
        ctx->slabs.clear();
        ctx->modules.clear();
        ctx->kernels.clear();
        ctx->streams.clear();
        ctx->events.clear();
        ctx->arrays.clear();
        ctx->surfaces.clear();
        ctx->spill_smem_buf = nil;
        ctx->spill_lmem_buf = nil;
        pthread_mutex_unlock(&ctx->lock);
        pthread_cond_destroy(&ctx->precompile_cv);
        pthread_mutex_destroy(&ctx->lock);
        delete ctx;
    }
}

static bool bs_is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static void bs_scan_fn_refs(const std::string &code, const std::string &self_name, std::vector<std::string> &out) {
    std::unordered_set<std::string> seen;
    size_t pos = 0;
    while ((pos = code.find("_fn_", pos)) != std::string::npos) {
        if (pos > 0 && bs_is_ident_char(code[pos - 1])) {
            pos += 4;
            continue;
        }
        size_t end = pos + 4;
        while (end < code.size() && bs_is_ident_char(code[end])) {
            end++;
        }
        std::string nm = code.substr(pos, end - pos);
        if (nm != self_name && seen.insert(nm).second) {
            out.push_back(std::move(nm));
        }
        pos = end;
    }
}

struct ParsedMslModule {
    std::string preamble_core;
    std::vector<std::string> vis_fn_order;
    std::unordered_map<std::string, std::string> vis_fn_defs;
    std::unordered_map<std::string, std::vector<std::string>> fn_callees;
    std::unordered_map<std::string, std::string> kernel_bodies;
};

static bool bs_parse_msl_module(const std::string &msl_full, ParsedMslModule &out) {
    size_t first_vis_fn = msl_full.find("\n[[visible]] void _fn_");
    size_t first_k = msl_full.find("\nkernel void ");
    size_t body_start = std::min(
        first_vis_fn == std::string::npos ? msl_full.size() : first_vis_fn + 1,
        first_k == std::string::npos ? msl_full.size() : first_k + 1
    );
    out.preamble_core = msl_full.substr(0, body_start);

    // Parse [[visible]] void _fn_* definitions before kernels in VFT declaration order
    size_t fn_section_end = (first_k == std::string::npos) ? msl_full.size() : first_k + 1;
    size_t pos = body_start;
    while (pos < fn_section_end) {
        while (pos < fn_section_end && (msl_full[pos] == '\n' || msl_full[pos] == '\r')) {
            pos++;
        }
        if (pos >= fn_section_end) break;
        static const char kVisPrefix[] = "[[visible]] void _fn_";
        if (msl_full.compare(pos, sizeof(kVisPrefix) - 1, kVisPrefix) != 0) {
            size_t nl = msl_full.find('\n', pos);
            pos = (nl == std::string::npos) ? fn_section_end : nl + 1;
            continue;
        }
        size_t name_start = pos + 17; // points at "_fn_..."
        size_t lp = msl_full.find('(', name_start);
        size_t nl = msl_full.find('\n', pos);
        if (lp == std::string::npos || nl == std::string::npos) break;
        std::string fn_name = msl_full.substr(name_start, lp - name_start);
        size_t end_brace = msl_full.find("\n}\n", nl);
        size_t end_pos = (end_brace == std::string::npos) ? fn_section_end : end_brace + 3;
        std::string def = msl_full.substr(pos, end_pos - pos);
        std::vector<std::string> refs;
        bs_scan_fn_refs(def, fn_name, refs);
        out.vis_fn_order.push_back(fn_name);
        out.vis_fn_defs[fn_name] = std::move(def);
        out.fn_callees[fn_name] = std::move(refs);
        pos = end_pos;
    }

    if (first_k != std::string::npos) {
        size_t kpos = first_k + 1;
        while (kpos < msl_full.size()) {
            size_t nxt = msl_full.find("\nkernel void ", kpos + 1);
            std::string chunk = (nxt == std::string::npos)
                ? msl_full.substr(kpos)
                : msl_full.substr(kpos, nxt - kpos + 1);
            size_t lp = chunk.find('(');
            if (lp != std::string::npos && lp > 12) {
                std::string kname = chunk.substr(12, lp - 12);
                out.kernel_bodies[kname] = std::move(chunk);
            }
            if (nxt == std::string::npos) break;
            kpos = nxt + 1;
        }
    }
    return true;
}

static void bs_compute_transitive_fns(
    const ParsedMslModule &pm,
    const std::string &kernel_body,
    std::set<std::string> &out_fns
) {
    std::vector<std::string> raw;
    bs_scan_fn_refs(kernel_body, "", raw);
    std::vector<std::string> queue;
    for (const auto &s : raw) {
        if (pm.vis_fn_defs.find(s) != pm.vis_fn_defs.end() && out_fns.insert(s).second) {
            queue.push_back(s);
        }
    }

    size_t idx = 0;
    while (idx < queue.size()) {
        std::string cur = queue[idx++];
        auto it = pm.fn_callees.find(cur);
        if (it == pm.fn_callees.end()) continue;
        for (const auto &nxt : it->second) {
            if (pm.vis_fn_defs.find(nxt) != pm.vis_fn_defs.end() && out_fns.insert(nxt).second) {
                queue.push_back(nxt);
            }
        }
    }
}

static std::string bs_build_unit_msl(
    const ParsedMslModule &pm,
    const std::vector<std::string> &kernel_names
) {
    size_t cap = pm.preamble_core.size() + 4096;
    for (const auto &kn : kernel_names) {
        auto kit = pm.kernel_bodies.find(kn);
        if (kit != pm.kernel_bodies.end()) cap += kit->second.size() + 2;
    }

    std::string out;
    out.reserve(cap);
    out.append(pm.preamble_core);
    out.push_back('\n');
    for (const auto &kn : kernel_names) {
        auto kit = pm.kernel_bodies.find(kn);
        if (kit != pm.kernel_bodies.end()) {
            out.append(kit->second);
            out.push_back('\n');
        }
    }
    return out;
}

static void bs_compile_vis_fn_unit(
    id<MTLDevice> dev,
    BsVisibleFnUnit &vu,
    id<MTLBinaryArchive> archive,
    bool archiveExisted,
    bool bypass_cache,
    bool &hit_all,
    bool &archiveDirty,
    std::string &out_err
) {
    NSString *srcNs = [NSString stringWithUTF8String:vu.msl_source.c_str()];
    if (!srcNs) {
        vu.attempted = true;
        vu.error = "UTF-8 conversion failed for visible fn " + vu.name;
        out_err = vu.error;
        hit_all = false;
        return;
    }

    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_2;

    NSError *lerr = nil;
    id<MTLLibrary> vlib = nil;
    for (int attempt = 0; attempt < 3; ++attempt) {
        lerr = nil;
        vlib = [dev newLibraryWithSource:srcNs options:opts error:&lerr];
        if (vlib) break;
        const char *msg = lerr ? lerr.localizedDescription.UTF8String : "";
        if (!strstr(msg, "XPC_ERROR_CONNECTION_INTERRUPTED")) break;
        usleep(250000);
    }
    if (!vlib) {
        vu.attempted = true;
        vu.error = lerr ? lerr.localizedDescription.UTF8String : ("newLibraryWithSource failed for " + vu.name);
        out_err = vu.error;
        hit_all = false;
        return;
    }
    vu.library = vlib;
    vu.attempted = true;

    NSString *fnName = [NSString stringWithUTF8String:vu.name.c_str()];
    NSError *ferr = nil;
    id<MTLFunction> bfn = nil;

    if (archive && archiveExisted && !bypass_cache) {
        MTLFunctionDescriptor *wfd = [MTLFunctionDescriptor new];
        wfd.name = fnName;
        wfd.options = MTLFunctionOptionCompileToBinary | MTLFunctionOptionFailOnBinaryArchiveMiss;
        wfd.binaryArchives = @[archive];
        bfn = [vlib newFunctionWithDescriptor:wfd error:&ferr];
        if (!bfn) hit_all = false;
    }
    if (!bfn) {
        hit_all = false;
        MTLFunctionDescriptor *cfd = [MTLFunctionDescriptor new];
        cfd.name = fnName;
        cfd.options = MTLFunctionOptionCompileToBinary;
        for (int attempt = 0; attempt < 3; ++attempt) {
            ferr = nil;
            bfn = [vlib newFunctionWithDescriptor:cfd error:&ferr];
            if (bfn) break;
            const char *msg = ferr ? ferr.localizedDescription.UTF8String : "";
            if (!strstr(msg, "XPC_ERROR_CONNECTION_INTERRUPTED")) break;
            usleep(250000);
        }
        if (bfn && archive) {
            @synchronized(archive) {
                NSError *aerr = nil;
                if ([archive addFunctionWithDescriptor:cfd library:vlib error:&aerr]) {
                    archiveDirty = true;
                }
            }
        }
    }
    if (!bfn) {
        vu.error = ferr ? ferr.localizedDescription.UTF8String : ("compileToBinary failed for " + vu.name);
        out_err = vu.error;
        vu.library = nil;
        vu.msl_source.clear();
        vu.msl_source.shrink_to_fit();
        return;
    }
    vu.bin_fn = bfn;
    vu.library = nil;
    vu.msl_source.clear();
    vu.msl_source.shrink_to_fit();
}

static void bs_compile_unit_psos(
    id<MTLDevice> dev,
    BsCompileUnit &unit,
    const std::vector<BsVisibleFnUnit> &vis_fns,
    std::vector<BsKernel *> &unit_kernels,
    id<MTLBinaryArchive> archive,
    bool archiveExisted,
    bool bypass_cache,
    bool &hit_all,
    bool &archiveDirty,
    std::string &out_err
) {
    NSString *unitNs = [NSString stringWithUTF8String:unit.msl_source.c_str()];
    if (!unitNs) {
        unit.attempted = true;
        unit.error = "UTF-8 conversion failed for MSL unit";
        out_err = unit.error;
        hit_all = false;
        return;
    }

    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_2;

    NSError *lerr = nil;
    id<MTLLibrary> klib = nil;
    for (int attempt = 0; attempt < 3; ++attempt) {
        lerr = nil;
        klib = [dev newLibraryWithSource:unitNs options:opts error:&lerr];
        if (klib) break;
        const char *msg = lerr ? lerr.localizedDescription.UTF8String : "";
        if (!strstr(msg, "XPC_ERROR_CONNECTION_INTERRUPTED")) break;
        usleep(250000);
    }
    if (!klib) {
        unit.attempted = true;
        unit.error = lerr ? lerr.localizedDescription.UTF8String : "newLibraryWithSource failed";
        out_err = unit.error;
        hit_all = false;
        return;
    }
    unit.library = klib;
    unit.attempted = true;

    for (BsKernel *k : unit_kernels) {
        NSString *fnName = [NSString stringWithUTF8String:k->msl_name.c_str()];
        id<MTLFunction> fn = [klib newFunctionWithName:fnName];
        if (!fn) {
            hit_all = false;
            k->compile_ok = 0;
            out_err = "newFunctionWithName returned nil for " + k->msl_name;
            continue;
        }

        MTLLinkedFunctions *linked = nil;
        if (!k->reach_vis_fns.empty()) {
            NSMutableArray<id<MTLFunction>> *binArr = [NSMutableArray arrayWithCapacity:k->reach_vis_fns.size()];
            bool missing = false;
            for (uint32_t fi : k->reach_vis_fns) {
                if (fi >= vis_fns.size() || !vis_fns[fi].bin_fn) {
                    missing = true;
                    out_err = (fi < vis_fns.size() && !vis_fns[fi].error.empty())
                        ? vis_fns[fi].error
                        : ("missing visible binary function idx " + std::to_string(fi));
                    break;
                }
                [binArr addObject:vis_fns[fi].bin_fn];
            }
            if (missing) {
                hit_all = false;
                k->compile_ok = 0;
                continue;
            }
            linked = [MTLLinkedFunctions new];
            linked.binaryFunctions = binArr;
        }

        MTLComputePipelineDescriptor *pdesc = [MTLComputePipelineDescriptor new];
        pdesc.computeFunction = fn;
        pdesc.threadGroupSizeIsMultipleOfThreadExecutionWidth = NO;
        if (linked) pdesc.linkedFunctions = linked;
        if (archive) pdesc.binaryArchives = @[archive];

        NSError *perr = nil;
        id<MTLComputePipelineState> pso = nil;
        if (archive && archiveExisted && !bypass_cache) {
            pso = [dev newComputePipelineStateWithDescriptor:pdesc
                                                     options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                  reflection:nil
                                                       error:&perr];
            if (!pso) hit_all = false;
        }
        if (!pso) {
            hit_all = false;
            for (int attempt = 0; attempt < 3; ++attempt) {
                perr = nil;
                pso = [dev newComputePipelineStateWithDescriptor:pdesc
                                                         options:MTLPipelineOptionNone
                                                      reflection:nil
                                                           error:&perr];
                if (pso) break;
                const char *msg = perr ? perr.localizedDescription.UTF8String : "";
                if (!strstr(msg, "XPC_ERROR_CONNECTION_INTERRUPTED")) break;
                usleep(250000);
            }
            if (pso && archive) {
                @synchronized(archive) {
                    if ([archive addComputePipelineFunctionsWithDescriptor:pdesc error:nil]) {
                        archiveDirty = true;
                    }
                }
            }
        }
        if (!pso) {
            k->compile_ok = 0;
            out_err = perr ? perr.localizedDescription.UTF8String : ("PSO creation failed for " + k->msl_name);
            continue;
        }
        k->pso = pso;
        if (!vis_fns.empty()) {
            MTLVisibleFunctionTableDescriptor *vdesc = [MTLVisibleFunctionTableDescriptor new];
            vdesc.functionCount = vis_fns.size();
            id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vdesc];
            if (vft) {
                for (uint32_t fi : k->reach_vis_fns) {
                    id<MTLFunctionHandle> fh = [pso functionHandleWithFunction:vis_fns[fi].bin_fn];
                    if (fh) {
                        [vft setFunction:fh atIndex:fi];
                    }
                }
            }
            k->vft = vft;
        }
        k->max_threads_per_block = (uint32_t)std::min<NSUInteger>(
            pso.maxTotalThreadsPerThreadgroup,
            k->max_threads_per_block ? k->max_threads_per_block : 1024);
        k->compile_ok = 1;
    }
    unit.library = nil;
    unit.msl_source.clear();
    unit.msl_source.shrink_to_fit();
}

static bool bs_ensure_kernel_pso_locked(BsMetalContext *ctx, BsKernel &k) {
    if (k.pso) return true;
    if (ctx->precompiled_only) return false;
    auto mit = ctx->modules.find(BsModuleKey{k.owner_client_id, k.module_id});
    if (mit == ctx->modules.end()) return false;
    BsModule &mod = mit->second;
    if (k.unit_idx >= mod.units.size()) return false;

    std::unique_lock compile_lock(ctx->compile_lock);
    NSString *binPath = [NSString stringWithUTF8String:mod.bin_archive_path.c_str()];
    NSURL *binURL = [NSURL fileURLWithPath:binPath];
    BOOL archExisted = [[NSFileManager defaultManager] fileExistsAtPath:binPath];
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    desc.url = archExisted ? binURL : nil;
    NSError *err = nil;
    id<MTLBinaryArchive> archive = [ctx->device newBinaryArchiveWithDescriptor:desc error:&err];
    if (!archive && archExisted) {
        desc.url = nil;
        archive = [ctx->device newBinaryArchiveWithDescriptor:desc error:&err];
        archExisted = NO;
    }

    std::vector<BsKernel *> unit_kerns;
    for (uint64_t kh : mod.kernel_handles) {
        auto kit = ctx->kernels.find(kh);
        if (kit != ctx->kernels.end() && kit->second.unit_idx == k.unit_idx) {
            unit_kerns.push_back(&kit->second);
        }
    }
    if (unit_kerns.empty()) unit_kerns.push_back(&k);

    bool hit = (archExisted != NO);
    bool dirty = false;
    std::string cerr;

    std::set<uint32_t> need_vis;
    for (BsKernel *uk : unit_kerns) {
        for (uint32_t fi : uk->reach_vis_fns) need_vis.insert(fi);
    }
    for (uint32_t fi : need_vis) {
        if (fi < mod.vis_fns.size() && !mod.vis_fns[fi].bin_fn) {
            bs_compile_vis_fn_unit(ctx->device, mod.vis_fns[fi], archive, archExisted != NO, false, hit, dirty, cerr);
        }
    }

    bs_compile_unit_psos(ctx->device, mod.units[k.unit_idx], mod.vis_fns, unit_kerns, archive, archExisted != NO, false, hit, dirty, cerr);
    if (archive && dirty) {
        // Never pass error:nil here: Metal dereferences it when serialization fails (appending to an archive holding a visible function does).
        [archive serializeToURL:binURL error:&err];
    }
    return k.pso != nil;
}

static std::string bs_ptx_cache_key(BsMetalContext *ctx, const char *ptx, size_t len) {
    return bs_sha256_hex((const uint8_t *)ptx, len, ctx->device.name.UTF8String, "bs-ptx2msl-v9");
}

// MTLCompilerService peaks at ~0.7 GB RSS per MB of MSL (7 GB for a 10.5 MB unit), so admit compiles by that estimate
static constexpr uint64_t bs_compile_cost(uint64_t msl_bytes) { return std::max<uint64_t>(256ull << 20, msl_bytes * 717); }
static constexpr bool bs_compile_admit(uint64_t used, long running, uint64_t cost, uint64_t budget, long max_jobs) {
    return running == 0 || (running < max_jobs && used + cost <= budget);  // an oversized unit still runs, alone
}
static_assert(bs_compile_admit(0, 0, bs_compile_cost(11u << 20), bs_compile_budget(8ull << 30), 18), "oversized unit runs alone");
static_assert(!bs_compile_admit(bs_compile_cost(2u << 20), 1, bs_compile_cost(2u << 20), bs_compile_budget(8ull << 30), 18), "8 GB: >2 MB units serial");
static_assert(!bs_compile_admit(bs_compile_cost(10u << 20), 1, bs_compile_cost(256u << 10), bs_compile_budget(16ull << 30), 18), "16 GB: march_cube runs alone");
static_assert(!bs_compile_admit(bs_compile_cost(5u << 20), 1, bs_compile_cost(3u << 20), bs_compile_budget(16ull << 30), 18), "16 GB: 5+3 MB serial");
static_assert(bs_compile_admit(bs_compile_cost(11u << 20), 1, bs_compile_cost(11u << 20), bs_compile_budget(64ull << 30), 18), "64 GB: both march_cubes together");
static_assert(!bs_compile_admit(0, 18, bs_compile_cost(0), bs_compile_budget(64ull << 30), 18), "core cap");

static void bs_compile_budgeted(BsMetalContext *ctx, const std::vector<size_t> &msl_sizes, void (^body)(size_t)) {
    std::vector<size_t> order(msl_sizes.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    // Largest first: the slowest units bound the wall time, so start them at t=0
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return msl_sizes[a] > msl_sizes[b]; });
    auto *p_order = &order;
    auto *p_sizes = &msl_sizes;
    dispatch_apply(order.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t index) {
        size_t unit = (*p_order)[index];
        uint64_t cost = bs_compile_cost((*p_sizes)[unit]);
        {
            std::unique_lock lock(ctx->compile_budget_lock);
            ctx->compile_budget_cv.wait(lock, [&] {
                return bs_compile_admit(ctx->compile_memory_used, ctx->compile_jobs_running,
                                        cost, ctx->compile_budget, ctx->compile_job_limit);
            });
            ctx->compile_memory_used += cost;
            ctx->compile_jobs_running++;
        }
        @autoreleasepool {
            body(unit);
        }
        {
            std::lock_guard lock(ctx->compile_budget_lock);
            ctx->compile_memory_used -= cost;
            ctx->compile_jobs_running--;
        }
        ctx->compile_budget_cv.notify_all();
    });
}

static int bs_compile_module_metal(
    BsMetalContext *ctx,
    const char     *ptx_src,
    size_t          ptx_len,
    bool            bypass_cache,
    bool            eager_pso,
    BsModule       *out_mod,
    std::vector<BsKernel> *out_kernels,
    std::string    *out_diag,
    double         *out_ptx2msl_ms,
    double         *out_mtl_ms,
    bool           *out_cache_hit,
    uint32_t       *out_spilled_kernels
) {
    if (out_spilled_kernels) *out_spilled_kernels = 0;

    NSString *cacheDir = bs_cache_dir();
    [[NSFileManager defaultManager] createDirectoryAtPath:cacheDir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    std::string hash = bs_ptx_cache_key(ctx, ptx_src, ptx_len);
    NSString *mslCachePath = [cacheDir stringByAppendingPathComponent:
        [NSString stringWithFormat:@"%s.msl", hash.c_str()]];
    double t0 = bs_now_ms();
    PtxModuleResult *ptx_res = ptx2msl_compile_module_cached(
        ptx_src, bypass_cache ? nullptr : mslCachePath.fileSystemRepresentation);
    double t1 = bs_now_ms();
    if (out_ptx2msl_ms) *out_ptx2msl_ms = t1 - t0;

    if (!ptx_res || (!ptx_res->msl_source && !ptx_res->ok)) {
        if (out_diag) {
            *out_diag = (ptx_res && ptx_res->error_message)
                ? std::string(ptx_res->error_message)
                : "ptx2msl_compile_module failed";
        }
        if (ptx_res) ptx2msl_free_result(ptx_res);
        return BS_ERR_UNSUPPORTED_PTX;
    }
    if (!ptx_res->ok && ptx_res->error_message && out_diag) {
        *out_diag = std::string(ptx_res->error_message);
    }

    NSString *binArchivePath = [cacheDir stringByAppendingPathComponent:
        [NSString stringWithFormat:@"%s.binarchive", hash.c_str()]];
    NSURL *binArchiveURL = [NSURL fileURLWithPath:binArchivePath];

    // Write MSL diagnostic cache file when small/normal (< 20 MB) or missing
    if (ptx_res->msl_source && ![[NSFileManager defaultManager] fileExistsAtPath:mslCachePath]) {
        NSString *mslStr = [NSString stringWithUTF8String:ptx_res->msl_source];
        if (mslStr) {
            [mslStr writeToFile:mslCachePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
    }

    id<MTLBuffer> constBuf = nil;
    uint64_t constSize = ptx_res->module_data_bytes;
    if (constSize > 0) {
        uint64_t allocSz = bs_align_up_64(constSize, 16);
        constBuf = [ctx->device newBufferWithLength:(NSUInteger)allocSz options:MTLResourceStorageModeShared];
        if (!constBuf) {
            if (out_diag) *out_diag = "could not allocate module data";
            ptx2msl_free_result(ptx_res);
            return BS_ERR_OUT_OF_MEMORY;
        }
        if (ptx_res->module_data_init) {
            memcpy(constBuf.contents, ptx_res->module_data_init, (size_t)constSize);
        }
    }

    std::unordered_map<std::string, BsSymbol> syms;
    for (uint32_t i = 0; i < ptx_res->symbol_count; ++i) {
        const PtxSymbolInfo &si = ptx_res->symbols[i];
        if (!si.name) continue;
        BsSymbol bs;
        bs.name = si.name;
        bs.offset = si.offset;
        bs.size_bytes = si.size_bytes;
        bs.space = si.space;
        syms[bs.name] = bs;
    }

    out_kernels->clear();
    std::vector<BsKernel> staged(ptx_res->kernel_count);
    uint32_t spilled_cnt = 0;
    for (uint32_t i = 0; i < ptx_res->kernel_count; ++i) {
        const PtxKernelInfo &ki = ptx_res->kernels[i];
        BsKernel &k = staged[i];
        k.unit_idx = 0;
        k.name = ki.name ? ki.name : "";
        k.msl_name = ki.msl_name ? ki.msl_name : "";
        k.param_total_bytes = ki.param_total_bytes;
        k.static_shared_bytes = ki.static_shared_bytes;
        k.spilled_shared_bytes = ki.spilled_shared_bytes;
        k.local_bytes = ki.local_bytes;
        k.max_threads_per_block = ki.max_threads_per_block;
        k.uses_dyn_shared = ki.uses_dyn_shared;
        k.uses_surfaces = ki.uses_surfaces;
        k.uses_locks = ki.uses_locks;
        k.compile_ok = ki.compile_ok;
        if (k.spilled_shared_bytes > 0) spilled_cnt++;
    }
    if (out_spilled_kernels) *out_spilled_kernels = spilled_cnt;

    // Extract visible helper units + pruned kernel compilation units
    std::vector<BsVisibleFnUnit> vis_fns;
    std::unordered_map<std::string, uint32_t> vis_fn_index;
    std::vector<BsCompileUnit> units;
    std::vector<std::vector<uint32_t>> unit_kernel_indices;
    if (ptx_res->msl_source) {
        std::string msl_full(ptx_res->msl_source);
        ParsedMslModule pm;
        bs_parse_msl_module(msl_full, pm);

        for (uint32_t fi = 0; fi < (uint32_t)pm.vis_fn_order.size(); ++fi) {
            const std::string &fn = pm.vis_fn_order[fi];
            vis_fn_index[fn] = fi;
            BsVisibleFnUnit vu;
            vu.name = fn;
            vu.msl_source = pm.preamble_core + "\n" + pm.vis_fn_defs[fn];
            vu.attempted = false;
            vis_fns.push_back(std::move(vu));
        }

        std::unordered_map<std::string, uint32_t> group_map;
        uint32_t tiny_count = 0;
        uint32_t single_idx = 0;

        for (uint32_t i = 0; i < ptx_res->kernel_count; ++i) {
            if (!ptx_res->kernels[i].compile_ok) {
                if (out_diag && ptx_res->kernels[i].error_message) {
                    *out_diag = ptx_res->kernels[i].error_message;
                }
                continue;
            }
            const std::string &kn = staged[i].msl_name;
            auto kbit = pm.kernel_bodies.find(kn);
            if (kbit == pm.kernel_bodies.end()) {
                staged[i].compile_ok = 0;
                if (out_diag) *out_diag = "missing MSL body for " + kn;
                continue;
            }
            std::set<std::string> reach;
            bs_compute_transitive_fns(pm, kbit->second, reach);
            for (const auto &rfn : reach) {
                auto vit = vis_fn_index.find(rfn);
                if (vit != vis_fn_index.end()) {
                    staged[i].reach_vis_fns.push_back(vit->second);
                }
            }
            std::sort(staged[i].reach_vis_fns.begin(), staged[i].reach_vis_fns.end());

            // Pack only tiny helper-free kernels (<4 KB, up to 4 per library) so large kernels
            // always compile in isolated single-kernel libraries without tripping XPC limits.
            std::string gkey;
            if (reach.empty() && kbit->second.size() < 4096) {
                gkey = "T:" + std::to_string(tiny_count / 4u);
                tiny_count++;
            } else {
                gkey = "S:" + std::to_string(single_idx++);
            }

            auto git = group_map.find(gkey);
            uint32_t uidx;
            if (git == group_map.end()) {
                uidx = (uint32_t)units.size();
                group_map[gkey] = uidx;
                BsCompileUnit u;
                u.attempted = false;
                units.push_back(std::move(u));
                unit_kernel_indices.emplace_back();
            } else {
                uidx = git->second;
            }
            staged[i].unit_idx = uidx;
            unit_kernel_indices[uidx].push_back(i);
        }

        // Materialize clean kernel-only MSL per unit (_fn_* bodies are compiled as [[visible]] binaries)
        for (size_t u = 0; u < units.size(); ++u) {
            std::vector<std::string> knames;
            for (uint32_t ki : unit_kernel_indices[u]) {
                knames.push_back(staged[ki].msl_name);
            }
            units[u].msl_source = bs_build_unit_msl(pm, knames);
        }
    }

    double t2 = bs_now_ms();
    BOOL archiveExisted = !bypass_cache && [[NSFileManager defaultManager] fileExistsAtPath:binArchivePath];
    bool hit = (archiveExisted != NO);
    bool archiveDirty = false;
    id<MTLBinaryArchive> archive = nil;

    bool should_compile_now = eager_pso || (archiveExisted != NO) || (ptx_len < 262144);
    const char *env_eager = getenv("BAMBUSCAN_EAGER_PSO");
    if (env_eager && atoi(env_eager) != 0) should_compile_now = true;

    if (should_compile_now && (!vis_fns.empty() || !units.empty())) {
        NSError *err = nil;
        MTLBinaryArchiveDescriptor *archDesc = [MTLBinaryArchiveDescriptor new];
        archDesc.url = archiveExisted ? binArchiveURL : nil;
        archive = [ctx->device newBinaryArchiveWithDescriptor:archDesc error:&err];
        if (!archive && archiveExisted) {
            archDesc.url = nil;
            archive = [ctx->device newBinaryArchiveWithDescriptor:archDesc error:&err];
            archiveExisted = NO;
        }
        hit = (archiveExisted != NO);

        // Step A: Compile all [[visible]] PTX .func binary functions
        if (!vis_fns.empty()) {
            size_t vcount = vis_fns.size();
            std::vector<uint8_t> v_hit(vcount, 1);
            std::vector<uint8_t> v_dirty(vcount, 0);
            std::vector<std::string> v_err(vcount);
            std::vector<size_t> v_sizes;
            for (const auto &v : vis_fns) v_sizes.push_back(v.msl_source.size());
            auto *p_vfns = &vis_fns;
            auto *p_vhit = &v_hit;
            auto *p_vdirty = &v_dirty;
            auto *p_verr = &v_err;
            bs_compile_budgeted(ctx, v_sizes, ^(size_t vi) {
                bool vh = (archiveExisted != NO);
                bool vd = false;
                std::string ve;
                bs_compile_vis_fn_unit(ctx->device, (*p_vfns)[vi], archive, archiveExisted != NO, bypass_cache, vh, vd, ve);
                (*p_vhit)[vi] = vh ? 1 : 0;
                (*p_vdirty)[vi] = vd ? 1 : 0;
                (*p_verr)[vi] = std::move(ve);
            });
            for (size_t vi = 0; vi < vcount; ++vi) {
                if (!v_hit[vi]) hit = false;
                if (v_dirty[vi]) archiveDirty = true;
                if (!v_err[vi].empty() && out_diag) *out_diag = v_err[vi];
            }
        }

        // Step B: Compile kernel compilation units linked against required visible binary functions
        size_t ucount = units.size();
        std::vector<uint8_t> u_hit(ucount, 1);
        std::vector<uint8_t> u_dirty(ucount, 0);
        std::vector<std::string> u_err(ucount);

        auto *p_units = &units;
        auto *p_vfns = &vis_fns;
        auto *p_uk = &unit_kernel_indices;
        auto *p_staged = &staged;
        auto *p_uhit = &u_hit;
        auto *p_udirty = &u_dirty;
        auto *p_uerr = &u_err;

        std::vector<size_t> u_sizes;
        for (const auto &u : units) u_sizes.push_back(u.msl_source.size());
        bs_compile_budgeted(ctx, u_sizes, ^(size_t u) {
            std::vector<BsKernel *> ptrs;
            ptrs.reserve((*p_uk)[u].size());
            for (uint32_t ki : (*p_uk)[u]) {
                ptrs.push_back(&(*p_staged)[ki]);
            }
            bool uh = (archiveExisted != NO);
            bool ud = false;
            std::string ue;
            bs_compile_unit_psos(ctx->device, (*p_units)[u], *p_vfns, ptrs, archive, archiveExisted != NO, bypass_cache, uh, ud, ue);
            (*p_uhit)[u] = uh ? 1 : 0;
            (*p_udirty)[u] = ud ? 1 : 0;
            (*p_uerr)[u] = std::move(ue);
        });

        for (size_t u = 0; u < ucount; ++u) {
            if (!u_hit[u]) hit = false;
            if (u_dirty[u]) archiveDirty = true;
            if (!u_err[u].empty() && out_diag) *out_diag = u_err[u];
        }

        if (archive && archiveDirty) {
            [archive serializeToURL:binArchiveURL error:&err];  // not nil, see bs_ensure_kernel_pso_locked
        }
    } else if (!vis_fns.empty() || !units.empty()) {
        hit = false;
    }

    double t3 = bs_now_ms();
    if (out_mtl_ms) *out_mtl_ms = t3 - t2;
    if (out_cache_hit) *out_cache_hit = hit;

    *out_kernels = std::move(staged);
    out_mod->library = nil;
    out_mod->const_buf = constBuf;
    out_mod->const_gpu_va = constBuf ? constBuf.gpuAddress : 0;
    out_mod->const_size_bytes = constBuf ? constBuf.length : 0;
    out_mod->bin_archive_path = binArchivePath.UTF8String;
    out_mod->vis_fns = std::move(vis_fns);
    out_mod->vis_fn_index = std::move(vis_fn_index);
    out_mod->units = std::move(units);
    out_mod->symbols = std::move(syms);

    ptx2msl_free_result(ptx_res);
    return BS_OK;
}

static int bs_precompile_module(BsMetalContext *ctx, const std::string &ptx) {
    std::string key = bs_ptx_cache_key(ctx, ptx.data(), ptx.size());
    pthread_mutex_lock(&ctx->lock);
    while (ctx->precompiling_modules.count(key)) {
        pthread_cond_wait(&ctx->precompile_cv, &ctx->lock);
    }
    bool prepared = ctx->precompiled_modules.count(key) != 0;
    if (prepared || ctx->precompiled_only) {
        pthread_mutex_unlock(&ctx->lock);
        return prepared ? BS_OK : BS_ERR_NOT_SUPPORTED;
    }
    ctx->precompiling_modules.insert(key);
    pthread_mutex_unlock(&ctx->lock);

    BsModule mod;
    std::vector<BsKernel> kernels;
    std::string diag;
    int rc;
    {
        std::shared_lock compile_lock(ctx->compile_lock);
        rc = bs_compile_module_metal(ctx, ptx.c_str(), ptx.size(), false, true,
                                     &mod, &kernels, &diag, nullptr, nullptr, nullptr, nullptr);
    }
    if (rc == BS_OK && std::any_of(kernels.begin(), kernels.end(), [](const BsKernel &kernel) {
        return !kernel.pso || !kernel.compile_ok;
    })) {
        rc = BS_ERR_COMPILE_FAILED;
    }
    if (rc != BS_OK) {
        fprintf(stderr, "CUDA precompile failed for %s (status %d): %s\n", key.c_str(), rc, diag.c_str());
    }
    pthread_mutex_lock(&ctx->lock);
    if (rc == BS_OK) {
        ctx->precompiled_modules.emplace(key,
            BsPrecompiledModule{mod.const_buf, std::move(mod.symbols), std::move(kernels)});
    }
    ctx->precompiling_modules.erase(key);
    pthread_cond_broadcast(&ctx->precompile_cv);
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

static int bs_load_precompiled_module_locked(
    BsMetalContext *ctx, const std::string &ptx, BsModule &mod,
    std::vector<BsKernel> &kernels, std::string &diag
) {
    std::string key = bs_ptx_cache_key(ctx, ptx.data(), ptx.size());
    auto found = ctx->precompiled_modules.find(key);
    if (found == ctx->precompiled_modules.end()) {
        diag = "no precompiled CUDA module for " + key;
        fprintf(stderr, "%s\n", diag.c_str());
        return BS_ERR_NOT_FOUND;
    }

    const BsPrecompiledModule &prepared = found->second;
    mod = {};
    if (prepared.const_buf) {
        mod.const_buf = [ctx->device newBufferWithBytes:prepared.const_buf.contents
                                                length:prepared.const_buf.length
                                               options:MTLResourceStorageModeShared];
        if (!mod.const_buf) {
            diag = "could not allocate module data";
            return BS_ERR_OUT_OF_MEMORY;
        }
        mod.const_gpu_va = mod.const_buf.gpuAddress;
        mod.const_size_bytes = mod.const_buf.length;
    }
    mod.symbols = prepared.symbols;
    kernels = prepared.kernels;
    return BS_OK;
}

static void bs_make_resp_hdr(const BsMsgHeader *req, BsMsgHeader *out, uint32_t status, uint32_t payload_sz) {
    memset(out, 0, sizeof(*out));
    out->magic = BAMBUSCAN_PROTOCOL_MAGIC;
    out->version = BAMBUSCAN_PROTOCOL_VERSION;
    out->cmd = req ? req->cmd : 0;
    out->status = status;
    out->request_id = req ? req->request_id : 0;
    out->payload_size = payload_sz;
    out->flags = 0;
}

static void bs_reset_client_locked(BsMetalContext *ctx, uint64_t client_id, bool reset_modules) {
    for (auto &skv : ctx->streams) {
        if (skv.first == 0 || skv.second.owner_client_id == client_id) {
            bs_flush_stream_locked(skv.second);
        }
    }
    bs_retire_all_completed_events_locked(ctx);

    for (auto it = ctx->events.begin(); it != ctx->events.end(); ) {
        if (it->second.owner_client_id == client_id) {
            it->second.recorded_cmd_buf = nil;
            it = ctx->events.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = ctx->streams.begin(); it != ctx->streams.end(); ) {
        if (it->first != 0 && it->second.owner_client_id == client_id) {
            if (it->second.queue && ctx->free_stream_queues.size() < 64) {
                ctx->free_stream_queues.push_back(it->second.queue);
            }
            it = ctx->streams.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = ctx->surfaces.begin(); it != ctx->surfaces.end(); ) {
        if (it->second.owner_client_id == client_id) {
            it = ctx->surfaces.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = ctx->arrays.begin(); it != ctx->arrays.end(); ) {
        if (it->second.owner_client_id == client_id) {
            it = ctx->arrays.erase(it);
        } else {
            ++it;
        }
    }
    if (reset_modules) {
        std::vector<BsModuleKey> mod_keys;
        for (const auto &mkv : ctx->modules) {
            if (mkv.first.client_id == client_id) {
                mod_keys.push_back(mkv.first);
            }
        }
        for (const auto &mk : mod_keys) {
            bs_erase_module_locked(ctx, mk);
        }
    }
    for (auto it = ctx->slabs.begin(); it != ctx->slabs.end(); ) {
        if (it->second.owner_client_id == client_id) {
            bs_free_slab(it->second);
            it = ctx->slabs.erase(it);
        } else {
            ++it;
        }
    }
    if (ctx->slabs.empty()) {
        ctx->spill_smem_buf = nil;
        ctx->spill_lmem_buf = nil;
    }
}

extern "C" void bs_metal_client_disconnect(BsMetalContext *ctx, uint64_t client_id) {
    if (!ctx) return;
    @autoreleasepool {
        pthread_mutex_lock(&ctx->lock);
        bs_reset_client_locked(ctx, client_id, true);
        pthread_mutex_unlock(&ctx->lock);
    }
}

extern "C" int bs_metal_handle_request(
    BsMetalContext    *ctx,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    uint32_t           payload_len,
    BsMsgHeader       *out_hdr,
    uint8_t          **out_payload,
    int               *out_fd
) {
    return bs_metal_handle_request_for_client(ctx, 0, hdr, payload, payload_len, out_hdr, out_payload, out_fd);
}

extern "C" int bs_metal_handle_request_for_client(
    BsMetalContext    *ctx,
    uint64_t           client_id,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    uint32_t           payload_len,
    BsMsgHeader       *out_hdr,
    uint8_t          **out_payload,
    int               *out_fd
) {
    if (!ctx || !hdr || !out_hdr || !out_payload || !out_fd) return -1;
    *out_payload = nullptr;
    *out_fd = -1;

    @autoreleasepool {
        uint32_t cmd = hdr->cmd;

        if (cmd == BS_CMD_PRECOMPILE_MODULE) {
            int rc = BS_ERR_INVALID_ARGUMENT;
            if (payload_len && !memchr(payload, '\0', payload_len)) {
                rc = bs_precompile_module(ctx, std::string((const char *)payload, payload_len));
            }
            bs_make_resp_hdr(hdr, out_hdr, rc, 0);
            return 0;
        }

        pthread_mutex_lock(&ctx->lock);
        if (cmd == BS_CMD_PING) {
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_CLIENT_RESET) {
            bool reset_modules = false;
            if (payload_len >= sizeof(BsClientResetReq) && payload) {
                BsClientResetReq rreq;
                memcpy(&rreq, payload, sizeof(rreq));
                reset_modules = (rreq.reset_modules != 0);
            }
            bs_reset_client_locked(ctx, client_id, reset_modules);
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_INIT) {
            BsInitResp *resp = (BsInitResp *)calloc(1, sizeof(BsInitResp));
            uint64_t totalMem = (uint64_t)ctx->device.recommendedMaxWorkingSetSize;
            uint64_t usedMem = (uint64_t)ctx->device.currentAllocatedSize;
            resp->total_unified_mem_bytes = totalMem;
            resp->free_unified_mem_bytes = (totalMem > usedMem) ? (totalMem - usedMem) : 0;
            resp->max_threadgroup_mem_bytes = (uint32_t)ctx->device.maxThreadgroupMemoryLength;
            resp->max_threads_per_threadgroup = (uint32_t)ctx->device.maxThreadsPerThreadgroup.width;
            resp->simd_width = 32;
            resp->supports_metal3 = [ctx->device supportsFamily:MTLGPUFamilyMetal3] ? 1 : 0;
            snprintf(resp->device_name, sizeof(resp->device_name), "%s", ctx->device.name.UTF8String);
            static const uint32_t gpu_core_count = bs_query_gpu_core_count();
            resp->gpu_core_count = gpu_core_count;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsInitResp));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_SHM_ALLOC) {
            if (payload_len < sizeof(BsShmAllocReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsShmAllocReq *req = (const BsShmAllocReq *)payload;
            BsSlab slab;
            int send_fd = -1;
            if (!bs_create_shm_slab(ctx, req->size_bytes, &slab, &send_fd)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_OUT_OF_MEMORY, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            slab.owner_client_id = client_id;
            ctx->slabs[slab.slab_id] = slab;
            BsShmAllocResp *resp = (BsShmAllocResp *)calloc(1, sizeof(BsShmAllocResp));
            resp->slab_id = slab.slab_id;
            resp->gpu_va = slab.gpu_va;
            resp->size_bytes = slab.size_bytes;
            *out_payload = (uint8_t *)resp;
            *out_fd = send_fd;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsShmAllocResp));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_SHM_FREE) {
            if (payload_len < sizeof(BsShmFreeReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsShmFreeReq *req = (const BsShmFreeReq *)payload;
            auto it = ctx->slabs.find(req->slab_id);
            if (it == ctx->slabs.end() || it->second.owner_client_id != client_id) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            for (auto &skv : ctx->streams) {
                bs_flush_stream_locked(skv.second);
            }
            bs_retire_all_completed_events_locked(ctx);
            bs_free_slab(it->second);
            ctx->slabs.erase(it);
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_FINISH_PRECOMPILE) {
            bool ready = !payload_len && !ctx->precompiled_modules.empty() &&
                         ctx->precompiling_modules.empty() &&
                         (ctx->precompiled_only || ctx->modules.empty());
            if (ready) ctx->precompiled_only = true;
            bs_make_resp_hdr(hdr, out_hdr, ready ? BS_OK : BS_ERR_INVALID_ARGUMENT, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_REGISTER_MODULE) {
            if (payload_len < sizeof(BsRegisterModuleReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsRegisterModuleReq *req = (const BsRegisterModuleReq *)payload;
            size_t off = sizeof(BsRegisterModuleReq);
            uint32_t best_arch = 0;
            const char *best_ptx = nullptr;
            uint32_t best_ptx_len = 0;
            for (uint32_t i = 0; i < req->ptx_count; ++i) {
                if (off + 8 > payload_len) break;
                uint32_t sm_arch = 0, ptx_len = 0;
                memcpy(&sm_arch, payload + off, 4);
                memcpy(&ptx_len, payload + off + 4, 4);
                off += 8;
                if (off + ptx_len > payload_len) break;
                if (!best_ptx || sm_arch >= best_arch) {
                    best_arch = sm_arch;
                    best_ptx = (const char *)(payload + off);
                    best_ptx_len = ptx_len;
                }
                off += (size_t)bs_align_up_64(ptx_len, 8);
            }
            if (!best_ptx || best_ptx_len == 0) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            std::string ptx_copy(best_ptx, best_ptx_len);
            while (!ptx_copy.empty() && ptx_copy.back() == '\0') ptx_copy.pop_back();

            BsModule mod;
            std::vector<BsKernel> kerns;
            std::string diag;
            int rc;
            if (ctx->precompiled_only) {
                rc = bs_load_precompiled_module_locked(ctx, ptx_copy, mod, kerns, diag);
            } else {
                std::unique_lock compile_lock(ctx->compile_lock);
                rc = bs_compile_module_metal(
                    ctx, ptx_copy.c_str(), ptx_copy.size(), false, false,
                    &mod, &kerns, &diag, nullptr, nullptr, nullptr, nullptr);
            }
            if (rc != BS_OK) {
                uint32_t dlen = (uint32_t)(diag.size() + 1);
                uint8_t *rbuf = (uint8_t *)calloc(1, sizeof(BsRegisterModuleResp) + dlen);
                BsRegisterModuleResp *r = (BsRegisterModuleResp *)rbuf;
                r->compiled_ok = 0;
                memcpy(rbuf + sizeof(BsRegisterModuleResp), diag.c_str(), dlen);
                *out_payload = rbuf;
                bs_make_resp_hdr(hdr, out_hdr, (uint32_t)rc, (uint32_t)(sizeof(BsRegisterModuleResp) + dlen));
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }

            BsModuleKey mkey{client_id, req->module_id};
            bs_erase_module_locked(ctx, mkey);

            size_t total_resp_sz = sizeof(BsRegisterModuleResp);
            for (auto &k : kerns) {
                k.owner_client_id = client_id;
                k.module_id = req->module_id;
                k.handle = ctx->next_kernel_handle++;
                mod.kernel_handles.push_back(k.handle);
                ctx->kernels[k.handle] = k;
                total_resp_sz += sizeof(BsKernelInfo) + bs_align_up_64(k.name.size() + 1, 8);
            }
            ctx->modules[mkey] = std::move(mod);
            uint8_t *rbuf = (uint8_t *)calloc(1, total_resp_sz);
            BsRegisterModuleResp *r = (BsRegisterModuleResp *)rbuf;
            r->const_gpu_va = ctx->modules[mkey].const_gpu_va;
            r->const_size_bytes = ctx->modules[mkey].const_size_bytes;
            r->kernel_count = (uint32_t)kerns.size();
            r->compiled_ok = 1;
            size_t wo = sizeof(BsRegisterModuleResp);
            for (const auto &k : kerns) {
                BsKernelInfo *ki = (BsKernelInfo *)(rbuf + wo);
                ki->kernel_handle = k.handle;
                ki->param_total_bytes = k.param_total_bytes;
                ki->static_shared_bytes = k.static_shared_bytes;
                ki->max_threads_per_block = k.max_threads_per_block;
                ki->num_regs = 32;
                ki->name_len = (uint32_t)(k.name.size() + 1);
                ki->compile_ok = k.compile_ok;
                memcpy(rbuf + wo + sizeof(BsKernelInfo), k.name.c_str(), k.name.size() + 1);
                wo += sizeof(BsKernelInfo) + bs_align_up_64(ki->name_len, 8);
            }
            *out_payload = rbuf;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, (uint32_t)total_resp_sz);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_UNREGISTER_MODULE) {
            if (payload_len < 8) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            uint64_t mod_id = 0;
            memcpy(&mod_id, payload, 8);
            bs_erase_module_locked(ctx, BsModuleKey{client_id, mod_id});
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_MEMCPY_TO_SYMBOL) {
            if (payload_len < sizeof(BsMemcpyToSymbolReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsMemcpyToSymbolReq *req = (const BsMemcpyToSymbolReq *)payload;
            auto mit = ctx->modules.find(BsModuleKey{client_id, req->module_id});
            if (mit == ctx->modules.end()) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            size_t name_off = sizeof(BsMemcpyToSymbolReq);
            size_t data_off = name_off + (size_t)bs_align_up_64(req->name_len, 8);
            if (data_off + req->size_bytes > payload_len) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            std::string sym((const char *)(payload + name_off), strnlen((const char *)(payload + name_off), req->name_len));
            auto sit = mit->second.symbols.find(sym);
            if (sit == mit->second.symbols.end() || !mit->second.const_buf) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            if (req->offset + req->size_bytes > sit->second.size_bytes) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            uint8_t *dst = (uint8_t *)mit->second.const_buf.contents + sit->second.offset + req->offset;
            memcpy(dst, payload + data_off, (size_t)req->size_bytes);
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_STREAM_CREATE) {
            BsStream st;
            st.stream_id = ctx->next_stream_id++;
            st.owner_client_id = client_id;
            if (ctx->free_stream_queues.empty()) {
                st.queue = [ctx->device newCommandQueue];
            } else {
                st.queue = ctx->free_stream_queues.back();
                ctx->free_stream_queues.pop_back();
            }
            st.last_cmd_buf = nil;
            st.last_cmd_buf_tag = 0;
            ctx->streams[st.stream_id] = st;
            BsStreamCreateResp *resp = (BsStreamCreateResp *)calloc(1, sizeof(BsStreamCreateResp));
            resp->stream_id = st.stream_id;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsStreamCreateResp));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_STREAM_DESTROY) {
            if (payload_len < sizeof(BsStreamOpReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsStreamOpReq *req = (const BsStreamOpReq *)payload;
            auto it = ctx->streams.find(req->stream_id);
            if (req->stream_id != 0 && it != ctx->streams.end()) {
                bs_flush_stream_locked(it->second);
                if (it->second.queue && ctx->free_stream_queues.size() < 64) {
                    ctx->free_stream_queues.push_back(it->second.queue);
                }
                ctx->streams.erase(it);
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_STREAM_SYNC) {
            if (payload_len < sizeof(BsStreamOpReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsStreamOpReq *req = (const BsStreamOpReq *)payload;
            auto it = ctx->streams.find(req->stream_id);
            id<MTLCommandBuffer> waitBuf = (it != ctx->streams.end()) ? bs_take_stream_wait_locked(it->second) : nil;
            pthread_mutex_unlock(&ctx->lock);
            if (waitBuf) [waitBuf waitUntilCompleted];
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            return 0;
        }

        if (cmd == BS_CMD_DEVICE_SYNC) {
            std::vector<id<MTLCommandBuffer>> waitBufs;
            for (auto &kv : ctx->streams) {
                id<MTLCommandBuffer> cb = bs_take_stream_wait_locked(kv.second);
                if (cb) waitBufs.push_back(cb);
            }
            pthread_mutex_unlock(&ctx->lock);
            for (id<MTLCommandBuffer> b : waitBufs) {
                [b waitUntilCompleted];
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_CREATE) {
            BsEvent ev;
            ev.event_id = ctx->next_event_id++;
            ev.owner_client_id = client_id;
            ev.flags = (payload_len >= sizeof(BsEventCreateReq)) ? ((const BsEventCreateReq *)payload)->flags : 0;
            ev.recorded_cmd_buf = nil;
            ev.recorded_seq = 0;
            ev.fallback_wall_ms = bs_now_ms();
            ev.gpu_start_time = 0.0;
            ev.gpu_end_time = 0.0;
            ev.cmd_buf_tag = 0;
            ev.recorded = false;
            ctx->events[ev.event_id] = ev;
            BsEventCreateResp *resp = (BsEventCreateResp *)calloc(1, sizeof(BsEventCreateResp));
            resp->event_id = ev.event_id;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsEventCreateResp));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_DESTROY) {
            if (payload_len >= sizeof(BsEventOpReq)) {
                ctx->events.erase(((const BsEventOpReq *)payload)->event_id);
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_RECORD) {
            if (payload_len < sizeof(BsEventRecordReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsEventRecordReq *req = (const BsEventRecordReq *)payload;
            auto eit = ctx->events.find(req->event_id);
            if (eit == ctx->events.end()) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            auto sit = ctx->streams.find(req->stream_id);
            if (sit == ctx->streams.end()) sit = ctx->streams.find(0);
            id<MTLCommandBuffer> cb = sit->second.last_cmd_buf;
            uint64_t cb_tag = sit->second.last_cmd_buf_tag;
            if (!cb) {
                cb = [sit->second.queue commandBuffer];
                uint64_t seq = ctx->next_shared_event_val++;
                cb_tag = ctx->next_cmd_buf_tag++;
                [cb encodeSignalEvent:ctx->shared_event value:seq];
                [cb commit];
                sit->second.last_cmd_buf = cb;
                sit->second.last_cmd_buf_tag = cb_tag;
                eit->second.recorded_seq = seq;
            } else {
                uint64_t seq = ctx->next_shared_event_val++;
                uint64_t marker_tag = ctx->next_cmd_buf_tag++;
                id<MTLCommandBuffer> marker = [sit->second.queue commandBuffer];
                [marker encodeSignalEvent:ctx->shared_event value:seq];
                [marker commit];
                sit->second.last_cmd_buf = marker;
                sit->second.last_cmd_buf_tag = marker_tag;
                eit->second.recorded_seq = seq;
                eit->second.recorded_cmd_buf = cb;
                cb = nil;
            }
            if (cb) eit->second.recorded_cmd_buf = cb;
            eit->second.cmd_buf_tag = cb_tag;
            eit->second.gpu_start_time = 0.0;
            eit->second.gpu_end_time = 0.0;
            eit->second.fallback_wall_ms = bs_now_ms();
            eit->second.recorded = true;
            bs_retire_completed_event_locked(eit->second);
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_SYNC) {
            if (payload_len < sizeof(BsEventOpReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            uint64_t ev_id = ((const BsEventOpReq *)payload)->event_id;
            auto eit = ctx->events.find(ev_id);
            id<MTLCommandBuffer> cb = (eit != ctx->events.end()) ? eit->second.recorded_cmd_buf : nil;
            uint64_t tag = (eit != ctx->events.end()) ? eit->second.cmd_buf_tag : 0;
            pthread_mutex_unlock(&ctx->lock);
            if (cb) {
                [cb waitUntilCompleted];
                pthread_mutex_lock(&ctx->lock);
                auto eit2 = ctx->events.find(ev_id);
                if (eit2 != ctx->events.end() && eit2->second.cmd_buf_tag == tag) {
                    bs_retire_completed_event_locked(eit2->second);
                }
                pthread_mutex_unlock(&ctx->lock);
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_QUERY) {
            if (payload_len < sizeof(BsEventOpReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            auto eit = ctx->events.find(((const BsEventOpReq *)payload)->event_id);
            uint32_t st = BS_OK;
            if (eit != ctx->events.end()) {
                bs_retire_completed_event_locked(eit->second);
                if (eit->second.recorded_cmd_buf) {
                    st = BS_ERR_NOT_FOUND;
                }
            }
            bs_make_resp_hdr(hdr, out_hdr, st, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_EVENT_ELAPSED) {
            if (payload_len < sizeof(BsEventElapsedReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsEventElapsedReq *req = (const BsEventElapsedReq *)payload;
            uint64_t id1 = req->start_event_id;
            uint64_t id2 = req->end_event_id;
            auto it1 = ctx->events.find(id1);
            auto it2 = ctx->events.find(id2);
            if (it1 == ctx->events.end() || it2 == ctx->events.end()) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            bs_retire_completed_event_locked(it1->second);
            bs_retire_completed_event_locked(it2->second);
            id<MTLCommandBuffer> b1 = it1->second.recorded_cmd_buf;
            id<MTLCommandBuffer> b2 = it2->second.recorded_cmd_buf;
            double e1 = it1->second.gpu_end_time;
            double s2 = it2->second.gpu_start_time, e2 = it2->second.gpu_end_time;
            uint64_t tag1 = it1->second.cmd_buf_tag, tag2 = it2->second.cmd_buf_tag;
            double w1 = it1->second.fallback_wall_ms;
            double w2 = it2->second.fallback_wall_ms;
            pthread_mutex_unlock(&ctx->lock);
            if (b1) {
                [b1 waitUntilCompleted];
                e1 = b1.GPUEndTime;
            }
            if (b2) {
                [b2 waitUntilCompleted];
                s2 = b2.GPUStartTime;
                e2 = b2.GPUEndTime;
            }
            if (b1 || b2) {
                pthread_mutex_lock(&ctx->lock);
                if (b1) {
                    auto r1 = ctx->events.find(id1);
                    if (r1 != ctx->events.end() && r1->second.cmd_buf_tag == tag1) {
                        bs_retire_completed_event_locked(r1->second);
                    }
                }
                if (b2) {
                    auto r2 = ctx->events.find(id2);
                    if (r2 != ctx->events.end() && r2->second.cmd_buf_tag == tag2) {
                        bs_retire_completed_event_locked(r2->second);
                    }
                }
                pthread_mutex_unlock(&ctx->lock);
            }
            float ms = 0.0f;
            if (e2 > 0.0 && e1 > 0.0 && tag1 != 0 && tag2 != 0 && tag2 != tag1) {
                ms = (float)((e2 - e1) * 1000.0);
            } else if (e2 > s2) {
                ms = (float)((e2 - s2) * 1000.0);
            } else {
                ms = (float)(w2 - w1);
            }
            if (ms < 0.0f) ms = 0.0f;
            BsEventElapsedResp *resp = (BsEventElapsedResp *)calloc(1, sizeof(BsEventElapsedResp));
            resp->elapsed_ms = ms;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsEventElapsedResp));
            return 0;
        }

        if (cmd == BS_CMD_STREAM_WAIT_EVENT) {
            if (payload_len < sizeof(BsStreamWaitEventReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsStreamWaitEventReq *req = (const BsStreamWaitEventReq *)payload;
            auto sit = ctx->streams.find(req->stream_id);
            if (sit == ctx->streams.end()) sit = ctx->streams.find(0);
            auto eit = ctx->events.find(req->event_id);
            if (eit != ctx->events.end() && eit->second.recorded_seq > 0) {
                id<MTLCommandBuffer> cb = [sit->second.queue commandBuffer];
                [cb encodeWaitForEvent:ctx->shared_event value:eit->second.recorded_seq];
                [cb commit];
                sit->second.last_cmd_buf = cb;
                sit->second.last_cmd_buf_tag = ctx->next_cmd_buf_tag++;
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_LAUNCH_BATCH) {
            if (payload_len < sizeof(BsBatchHeader)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsBatchHeader *bh = (const BsBatchHeader *)payload;
            auto sit = ctx->streams.find(bh->stream_id);
            if (sit == ctx->streams.end()) sit = ctx->streams.find(0);

            id<MTLCommandBuffer> cb = [sit->second.queue commandBuffer];
            id<MTLComputeCommandEncoder> cenc = nil;
            id<MTLBlitCommandEncoder> benc = nil;
            bool residency_bound = false;

            size_t off = sizeof(BsBatchHeader);
            uint32_t err_code = BS_OK;
            for (uint32_t i = 0; i < bh->op_count; ++i) {
                if (off + 4 > payload_len) { err_code = BS_ERR_INVALID_ARGUMENT; break; }
                uint32_t kind = 0;
                memcpy(&kind, payload + off, 4);

                if (kind == BS_BATCH_OP_LAUNCH) {
                    if (off + sizeof(BsBatchLaunchOp) > payload_len) { err_code = BS_ERR_INVALID_ARGUMENT; break; }
                    const BsBatchLaunchOp *op = (const BsBatchLaunchOp *)(payload + off);
                    off += sizeof(BsBatchLaunchOp);
                    if (off + op->param_bytes_len > payload_len) { err_code = BS_ERR_INVALID_ARGUMENT; break; }
                    const uint8_t *pbytes = payload + off;
                    off += (size_t)bs_align_up_64(op->param_bytes_len, 8);

                    auto kit = ctx->kernels.find(op->kernel_handle);
                    if (kit == ctx->kernels.end()) {
                        err_code = BS_ERR_NOT_FOUND;
                        break;
                    }
                    if (!kit->second.pso && !bs_ensure_kernel_pso_locked(ctx, kit->second)) {
                        err_code = BS_ERR_COMPILE_FAILED;
                        break;
                    }
                    const BsKernel &k = kit->second;
                    auto mit = ctx->modules.find(BsModuleKey{k.owner_client_id, k.module_id});
                    id<MTLBuffer> constBuf = (mit != ctx->modules.end() && mit->second.const_buf)
                        ? mit->second.const_buf
                        : ctx->dummy_const_buf;

                    uint32_t gx = op->grid_x ? op->grid_x : 1;
                    uint32_t gy = op->grid_y ? op->grid_y : 1;
                    uint32_t gz = op->grid_z ? op->grid_z : 1;
                    uint32_t bx = op->block_x ? op->block_x : 1;
                    uint32_t by = op->block_y ? op->block_y : 1;
                    uint32_t bz = op->block_z ? op->block_z : 1;

                    id<MTLBuffer> spillBuf = ctx->dummy_const_buf;
                    if (k.spilled_shared_bytes > 0) {
                        uint64_t grid_blocks = (uint64_t)gx * (uint64_t)gy * (uint64_t)gz;
                        uint64_t need = bs_align_up_64(grid_blocks * (uint64_t)k.spilled_shared_bytes, 4096);
                        if (need > kMaxRetainedSpillBytes) {
                            spillBuf = [ctx->device newBufferWithLength:(NSUInteger)need
                                                                options:MTLResourceStorageModeShared];
                        } else {
                            if (!ctx->spill_smem_buf || ctx->spill_smem_buf.length < need) {
                                ctx->spill_smem_buf = [ctx->device newBufferWithLength:(NSUInteger)need
                                                                                options:MTLResourceStorageModeShared];
                            }
                            spillBuf = ctx->spill_smem_buf;
                        }
                        if (!spillBuf) {
                            err_code = BS_ERR_OUT_OF_MEMORY;
                            break;
                        }
                    }

                    id<MTLBuffer> lmemBuf = ctx->dummy_const_buf;
                    if (k.local_bytes > 0) {
                        uint64_t grid_threads = (uint64_t)gx * (uint64_t)gy * (uint64_t)gz *
                                                (uint64_t)bx * (uint64_t)by * (uint64_t)bz;
                        uint64_t need_lmem = bs_align_up_64(grid_threads * (uint64_t)k.local_bytes, 4096);
                        if (need_lmem > kMaxRetainedSpillBytes) {
                            lmemBuf = [ctx->device newBufferWithLength:(NSUInteger)need_lmem
                                                               options:MTLResourceStorageModeShared];
                        } else {
                            if (!ctx->spill_lmem_buf || ctx->spill_lmem_buf.length < need_lmem) {
                                ctx->spill_lmem_buf = [ctx->device newBufferWithLength:(NSUInteger)need_lmem
                                                                                options:MTLResourceStorageModeShared];
                            }
                            lmemBuf = ctx->spill_lmem_buf;
                        }
                        if (!lmemBuf) {
                            err_code = BS_ERR_OUT_OF_MEMORY;
                            break;
                        }
                    }

                    if (benc) { [benc endEncoding]; benc = nil; residency_bound = false; }
                    if (!cenc) { cenc = [cb computeCommandEncoder]; }
                    if (!residency_bound) {
                        MTLResourceUsage rw = MTLResourceUsageRead | MTLResourceUsageWrite;
                        for (const auto &skv : ctx->slabs) {
                            [cenc useResource:skv.second.mtl_buf usage:rw];
                        }
                        for (const auto &akv : ctx->arrays) {
                            [cenc useResource:akv.second.mtl_buf usage:rw];
                        }
                        for (const auto &sfkv : ctx->surfaces) {
                            [cenc useResource:sfkv.second.desc_buf usage:MTLResourceUsageRead];
                        }
                        for (const auto &mkv : ctx->modules) {
                            if (mkv.second.const_buf) [cenc useResource:mkv.second.const_buf usage:rw];
                        }
                        residency_bound = true;
                    }
                    if (k.spilled_shared_bytes > 0) {
                        [cenc useResource:spillBuf usage:(MTLResourceUsageRead | MTLResourceUsageWrite)];
                    }
                    if (k.local_bytes > 0) {
                        [cenc useResource:lmemBuf usage:(MTLResourceUsageRead | MTLResourceUsageWrite)];
                    }

                    [cenc setComputePipelineState:k.pso];
                    if (op->param_bytes_len == 0) {
                        uint8_t z[16] = {0};
                        [cenc setBytes:z length:sizeof(z) atIndex:0];
                    } else if (op->param_bytes_len <= 4096) {
                        [cenc setBytes:pbytes length:op->param_bytes_len atIndex:0];
                    } else {
                        id<MTLBuffer> pb = [ctx->device newBufferWithBytes:pbytes
                                                                    length:op->param_bytes_len
                                                                   options:MTLResourceStorageModeShared];
                        if (!pb) {
                            err_code = BS_ERR_OUT_OF_MEMORY;
                            break;
                        }
                        [cenc setBuffer:pb offset:0 atIndex:0];
                    }
                    [cenc setBuffer:constBuf offset:0 atIndex:1];
                    [cenc setBuffer:ctx->dummy_surfaces_buf offset:0 atIndex:2];
                    [cenc setBuffer:ctx->locks_buf offset:0 atIndex:3];
                    [cenc setBuffer:spillBuf offset:0 atIndex:4];
                    [cenc setBuffer:lmemBuf offset:0 atIndex:5];
                    if (k.vft) {
                        [cenc setVisibleFunctionTable:k.vft atBufferIndex:6];
                    }

                    if (k.uses_dyn_shared != 0) {
                        uint32_t dyn_smem = op->shared_mem_bytes ? op->shared_mem_bytes : 16u;
                        [cenc setThreadgroupMemoryLength:dyn_smem atIndex:0];
                    }

                    [cenc dispatchThreadgroups:MTLSizeMake(gx, gy, gz)
                         threadsPerThreadgroup:MTLSizeMake(bx, by, bz)];
                } else if (kind == BS_BATCH_OP_MEMSET) {
                    if (off + sizeof(BsBatchMemsetOp) > payload_len) { err_code = BS_ERR_INVALID_ARGUMENT; break; }
                    const BsBatchMemsetOp *op = (const BsBatchMemsetOp *)(payload + off);
                    off += sizeof(BsBatchMemsetOp);
                    if (op->count_bytes > 0) {
                        id<MTLBuffer> buf = nil;
                        uint64_t boff = 0;
                        if (bs_find_buf_for_va(ctx, op->dst_gpu_va, &buf, &boff)) {
                            if (cenc) { [cenc endEncoding]; cenc = nil; }
                            if (!benc) { benc = [cb blitCommandEncoder]; }
                            [benc fillBuffer:buf range:NSMakeRange((NSUInteger)boff, (NSUInteger)op->count_bytes) value:(uint8_t)(op->value & 0xFF)];
                        } else {
                            err_code = BS_ERR_INVALID_ARGUMENT;
                            break;
                        }
                    }
                } else if (kind == BS_BATCH_OP_MEMCPY) {
                    if (off + sizeof(BsBatchMemcpyOp) > payload_len) { err_code = BS_ERR_INVALID_ARGUMENT; break; }
                    const BsBatchMemcpyOp *op = (const BsBatchMemcpyOp *)(payload + off);
                    off += sizeof(BsBatchMemcpyOp);
                    if (op->count_bytes > 0) {
                        id<MTLBuffer> dbuf = nil, sbuf = nil;
                        uint64_t doff = 0, soff = 0;
                        if (bs_find_buf_for_va(ctx, op->dst_gpu_va, &dbuf, &doff) &&
                            bs_find_buf_for_va(ctx, op->src_gpu_va, &sbuf, &soff)) {
                            if (cenc) { [cenc endEncoding]; cenc = nil; }
                            if (!benc) { benc = [cb blitCommandEncoder]; }
                            [benc copyFromBuffer:sbuf
                                    sourceOffset:(NSUInteger)soff
                                        toBuffer:dbuf
                               destinationOffset:(NSUInteger)doff
                                            size:(NSUInteger)op->count_bytes];
                        } else {
                            err_code = BS_ERR_INVALID_ARGUMENT;
                            break;
                        }
                    }
                } else {
                    err_code = BS_ERR_INVALID_ARGUMENT;
                    break;
                }
            }

            if (cenc) { [cenc endEncoding]; cenc = nil; }
            if (benc) { [benc endEncoding]; benc = nil; }
            if (err_code != BS_OK) {
                bs_make_resp_hdr(hdr, out_hdr, err_code, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            [cb commit];
            bs_note_gpu_activity(ctx);
            sit->second.last_cmd_buf = cb;
            sit->second.last_cmd_buf_tag = ctx->next_cmd_buf_tag++;
            bool sync_after = (bh->sync_after != 0);
            if (sync_after) {
                bs_take_stream_wait_locked(sit->second);
            }
            pthread_mutex_unlock(&ctx->lock);
            if (sync_after) {
                [cb waitUntilCompleted];
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            return 0;
        }

        if (cmd == BS_CMD_FUNC_GET_ATTRS) {
            if (payload_len < sizeof(BsFuncAttrsReq)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            const BsFuncAttrsReq *req = (const BsFuncAttrsReq *)payload;
            auto kit = ctx->kernels.find(req->kernel_handle);
            if (kit == ctx->kernels.end()) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            if (!kit->second.pso) {
                bs_ensure_kernel_pso_locked(ctx, kit->second);
            }
            BsFuncAttrsResp *resp = (BsFuncAttrsResp *)calloc(1, sizeof(BsFuncAttrsResp));
            resp->max_threads_per_block = kit->second.max_threads_per_block;
            resp->shared_size_bytes = kit->second.static_shared_bytes;
            resp->local_size_bytes = kit->second.local_bytes;
            resp->num_regs = 32;
            resp->ptx_version = 84;
            resp->binary_version = 86;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(BsFuncAttrsResp));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_SURFACE_CREATE) {
            if (payload_len < sizeof(BsSurfaceDesc)) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            id<MTLBuffer> dbuf = [ctx->device newBufferWithLength:sizeof(BsSurfaceDesc) options:MTLResourceStorageModeShared];
            if (!dbuf) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_OUT_OF_MEMORY, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            memcpy(dbuf.contents, payload, sizeof(BsSurfaceDesc));
            BsSurface sf;
            sf.handle = dbuf.gpuAddress;
            sf.owner_client_id = client_id;
            sf.desc_buf = dbuf;
            ctx->surfaces[sf.handle] = sf;
            uint64_t *resp = (uint64_t *)calloc(1, sizeof(uint64_t));
            *resp = sf.handle;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, sizeof(uint64_t));
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_SURFACE_DESTROY) {
            if (payload_len >= sizeof(uint64_t)) {
                uint64_t h = 0;
                memcpy(&h, payload, 8);
                ctx->surfaces.erase(h);
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_ARRAY_ALLOC) {
            if (payload_len < 32) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            uint32_t args[8] = {0};
            memcpy(args, payload, 32);
            uint32_t w = std::max(1u, args[0]);
            uint32_t h = std::max(1u, args[1]);
            uint32_t d = std::max(1u, args[2]);
            uint32_t eb = std::max(1u, args[3]);
            uint32_t pitch = w * eb;
            uint64_t total = bs_align_up_64((uint64_t)pitch * h * d, 16);
            id<MTLBuffer> abuf = [ctx->device newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModeShared];
            if (!abuf) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_OUT_OF_MEMORY, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            memset(abuf.contents, 0, abuf.length);
            BsArray arr;
            arr.array_id = ctx->next_array_id++;
            arr.owner_client_id = client_id;
            arr.slab_id = 0;
            arr.gpu_va = abuf.gpuAddress;
            arr.width = w;
            arr.height = h;
            arr.depth = d;
            arr.pitch_bytes = pitch;
            arr.element_bytes = eb;
            arr.channels = args[4];
            arr.format_kind = args[5];
            arr.mtl_buf = abuf;
            ctx->arrays[arr.array_id] = arr;
            uint64_t *resp = (uint64_t *)calloc(2, sizeof(uint64_t));
            resp[0] = arr.array_id;
            resp[1] = arr.gpu_va;
            *out_payload = (uint8_t *)resp;
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 16);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_ARRAY_FREE) {
            if (payload_len >= 8) {
                uint64_t aid = 0;
                memcpy(&aid, payload, 8);
                ctx->arrays.erase(aid);
            }
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        if (cmd == BS_CMD_ARRAY_UPLOAD) {
            if (payload_len < 16) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            uint64_t aid = 0, byte_off = 0;
            memcpy(&aid, payload, 8);
            memcpy(&byte_off, payload + 8, 8);
            auto ait = ctx->arrays.find(aid);
            if (ait == ctx->arrays.end() || !ait->second.mtl_buf) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_FOUND, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            size_t copy_sz = payload_len - 16;
            if (byte_off + copy_sz > ait->second.mtl_buf.length) {
                bs_make_resp_hdr(hdr, out_hdr, BS_ERR_INVALID_ARGUMENT, 0);
                pthread_mutex_unlock(&ctx->lock);
                return 0;
            }
            memcpy((uint8_t *)ait->second.mtl_buf.contents + byte_off, payload + 16, copy_sz);
            bs_make_resp_hdr(hdr, out_hdr, BS_OK, 0);
            pthread_mutex_unlock(&ctx->lock);
            return 0;
        }

        bs_make_resp_hdr(hdr, out_hdr, BS_ERR_NOT_SUPPORTED, 0);
        pthread_mutex_unlock(&ctx->lock);
        return -1;
    }
}

extern "C" int bs_metal_send_response(
    int                client_fd,
    const BsMsgHeader *hdr,
    const uint8_t     *payload,
    int                fd_to_send
) {
    struct iovec iov;
    iov.iov_base = (void *)hdr;
    iov.iov_len = sizeof(*hdr);

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    if (fd_to_send >= 0) {
        memset(cmsg_buf, 0, sizeof(cmsg_buf));
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd_to_send, sizeof(int));
    }

    ssize_t sent = sendmsg(client_fd, &msg, 0);
    if (sent != (ssize_t)sizeof(*hdr)) return -1;

    if (hdr->payload_size > 0 && payload) {
        size_t off = 0;
        while (off < hdr->payload_size) {
            ssize_t n = write(client_fd, payload + off, hdr->payload_size - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            off += (size_t)n;
        }
    }
    return 0;
}

extern "C" int bs_metal_compile_ptx_benchmark_ex(
    BsMetalContext *ctx,
    const char     *ptx_src,
    size_t          ptx_len,
    bool            bypass_cache,
    uint32_t       *out_kernel_count,
    uint32_t       *out_kernel_ok_count,
    uint32_t       *out_spilled_count,
    double         *out_ptx2msl_ms,
    double         *out_mtl_ms,
    int            *out_cache_hit,
    char           *err_buf,
    size_t          err_cap
) {
    if (!ctx || !ptx_src) return -1;
    @autoreleasepool {
        pthread_mutex_lock(&ctx->lock);
        BsModule mod;
        std::vector<BsKernel> kerns;
        std::string diag;
        bool hit = false;
        int rc;
        {
            std::unique_lock compile_lock(ctx->compile_lock);
            rc = bs_compile_module_metal(
                ctx, ptx_src, ptx_len, bypass_cache, true,
                &mod, &kerns, &diag, out_ptx2msl_ms, out_mtl_ms, &hit, out_spilled_count);
        }
        uint32_t ok_cnt = 0;
        for (const auto &k : kerns) {
            if (k.compile_ok) ok_cnt++;
        }
        if (out_kernel_count) *out_kernel_count = (uint32_t)kerns.size();
        if (out_kernel_ok_count) *out_kernel_ok_count = ok_cnt;
        if (out_cache_hit) *out_cache_hit = hit ? 1 : 0;
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", diag.c_str());
        }
        pthread_mutex_unlock(&ctx->lock);
        return rc;
    }
}

extern "C" int bs_metal_compile_ptx_benchmark(
    BsMetalContext *ctx,
    const char     *ptx_src,
    size_t          ptx_len,
    bool            bypass_cache,
    uint32_t       *out_kernel_count,
    uint32_t       *out_kernel_ok_count,
    double         *out_ptx2msl_ms,
    double         *out_mtl_ms,
    int            *out_cache_hit,
    char           *err_buf,
    size_t          err_cap
) {
    return bs_metal_compile_ptx_benchmark_ex(
        ctx, ptx_src, ptx_len, bypass_cache,
        out_kernel_count, out_kernel_ok_count, nullptr,
        out_ptx2msl_ms, out_mtl_ms, out_cache_hit,
        err_buf, err_cap);
}
