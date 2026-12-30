/* Exercise the Unix entry points with deterministic engine replies. */
#include "test.h"
#include <sys/sysctl.h>

static int pressure = 1;
static int reconnect_on_release;
static unsigned syncs, batches, releases, queries, attrs;
static uint32_t reply;

static int simulate(BsIpcClient *client, uint32_t cmd, const void *req, uint32_t n,
                    uint32_t *status, void **resp, uint32_t *len, int *fd) {
    CHECK(!fd);
    if (status) *status = reply;
    switch (cmd) {
        case BS_CMD_STREAM_SYNC:
        case BS_CMD_DEVICE_SYNC:
            ++syncs;
            break;
        case BS_CMD_LAUNCH_BATCH: {
            const BsBatchHeader *batch = req;
            CHECK(n == sizeof(*batch) + 2 * sizeof(BsBatchMemsetOp));
            CHECK(batch->sync_after && batch->op_count == 2);
            ++batches;
            break;
        }
        case BS_CMD_SHM_FREE:
            if (reconnect_on_release) ++client->generation;
            ++releases;
            break;
        case BS_CMD_EVENT_CREATE:
            *len = sizeof(BsEventCreateResp);
            *resp = calloc(1, *len);
            ((BsEventCreateResp *)*resp)->event_id = 7;
            break;
        case BS_CMD_EVENT_QUERY:
            ++queries;
            break;
        case BS_CMD_FUNC_GET_ATTRS:
            *len = sizeof(BsFuncAttrsResp);
            *resp = calloc(1, *len);
            ((BsFuncAttrsResp *)*resp)->num_regs = ++attrs;
            break;
        case BS_CMD_INIT:
            *len = sizeof(BsInitResp);
            *resp = calloc(1, *len);
            break;
        case BS_CMD_EVENT_RECORD:
        case BS_CMD_EVENT_DESTROY:
        case BS_CMD_CLIENT_RESET:
            break;
        default:
            CHECK(0);
    }
    return 0;
}

#define sysctlbyname(name, value, len, newval, newlen) ((void)(len), *(value) = pressure, 0)
#define bs_ipc_call simulate
#include "cudart64_12_unix.c"

static uint8_t *install_mapping(size_t size, uint64_t gpu) {
    uint8_t *cpu = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(cpu != MAP_FAILED);
    g_slabs[0] = (SlabInfo){.generation = g_ipc.generation, .cpu_base = cpu,
                            .gpu_va = gpu, .dedicated = 1, .size_bytes = size};
    g_allocs[0] = (AllocRec){.cpu_ptr = (uintptr_t)cpu, .gpu_va = gpu,
                             .size_bytes = size, .requested_bytes = size - 1};
    g_alloc_count = 1;
    return cpu;
}

static void check_memory(void) {
    size_t size = 4 * 1024 * 1024;
    uint64_t gpu = 0x100000000ull;
    g_slabs = calloc(2, sizeof(*g_slabs));
    g_slab_count = g_slab_cap = 2;
    g_allocs = calloc(1, sizeof(*g_allocs));
    g_alloc_cap = 1;
    uint8_t *cpu = install_mapping(size, gpu);
    CudartMemsetArgs fill = {.dst = gpu + 1, .count_bytes = 4096, .value = 0x123};
    reply = BS_ERR_INVALID_ARGUMENT;
    unix_memset(&fill);
    CHECK(fill.cuda_err == 1 && cpu[1] == 0 && syncs == 1);
    CHECK(free_mem_locked(gpu) == 1 && g_alloc_count == 1 && g_cached_slab == SIZE_MAX);
    reply = BS_OK;
    unix_memset(&fill);
    CHECK(!fill.cuda_err && cpu[0] == 0 && cpu[1] == 0x23 && cpu[4096] == 0x23 && cpu[4097] == 0);
    fill.dst = (uintptr_t)cpu + size - 4096;
    unix_memset(&fill);
    CHECK(fill.cuda_err == 1 && cpu[size-1] == 0);
    fill.dst = (uintptr_t)cpu;
    fill.is_async = 1;
    unix_memset(&fill);
    CHECK(!fill.cuda_err && !batches && !cpu[0]);
    fill.is_async = 0;
    unix_memset(&fill);
    CHECK(!fill.cuda_err && batches == 1 && !cpu[0]);

    CHECK(!free_mem_locked(gpu) && !releases && !g_alloc_count);
    CHECK(!find_slab_by_cpu((uintptr_t)cpu, NULL) && !find_slab_by_gpu(gpu, NULL));
    unix_memset(&fill);
    CHECK(fill.cuda_err == 1 && !cpu[0]);
    CudartAllocArgs alloc = {.size_bytes = size};
    unix_alloc(&alloc);
    CHECK(!alloc.cuda_err && alloc.ptr == (uintptr_t)cpu && find_slab_by_gpu(gpu, NULL));
    CHECK(!free_mem_locked(alloc.ptr));
    CudartMemInfoArgs info = {0};
    reply = BS_ERR_OUT_OF_MEMORY;
    unix_mem_info(&info);
    CHECK(info.cuda_err && releases == 1 && g_cached_slab == 0);
    reply = BS_OK;
    unix_mem_info(&info);
    CHECK(!info.cuda_err && releases == 2 && !g_slabs[0].cpu_base && g_cached_slab == SIZE_MAX);

    // Pressure forces immediate release even when the mapping fits the cache.
    install_mapping(size, gpu);
    pressure = 2;
    CHECK(!free_mem_locked(gpu) && releases == 3 && g_cached_slab == SIZE_MAX);
    pressure = 1;

    // A stale free must leave the new connection's cached slab alone.
    ++g_ipc.generation;
    install_mapping(size, gpu);
    g_slabs[1] = g_slabs[0];
    g_cached_slab = 1;
    install_mapping(size, gpu + size);
    --g_slabs[0].generation;
    CHECK(!free_mem_locked(gpu + size) && releases == 3 && g_cached_slab == 1);
    CHECK(!g_alloc_count && !g_slabs[0].cpu_base && g_slabs[1].cpu_base);

    // The release of the cached mapping can itself reconnect.
    install_mapping(size, gpu + size);
    reconnect_on_release = 1;
    CHECK(!free_mem_locked(gpu + size) && releases == 4 && g_cached_slab == SIZE_MAX);
    CHECK(!g_alloc_count && !g_slabs[0].cpu_base && !g_slabs[1].cpu_base);
    reconnect_on_release = 0;

    install_mapping(size, gpu);
    g_slabs[0].dedicated = 0;
    ++g_ipc.generation;
    CHECK(!free_mem_locked(gpu) && releases == 4 && !g_slabs[0].cpu_base);
}

static void check_queries(void) {
    CudartEventArgs event = {0};
    unix_event_create(&event);
    unix_event_query(&event);
    unix_event_query(&event);
    CHECK(!event.cuda_err && queries == 1);
    unix_event_record(&event);
    reply = BS_ERR_NOT_FOUND;
    unix_event_query(&event);
    CHECK(event.cuda_err == BS_CUDA_ERROR_NOT_READY && queries == 2);
    reply = BS_OK;
    unix_event_query(&event);
    unix_event_destroy(&event);
    unix_event_query(&event);
    CHECK(queries == 4);

    KernelRec kernels[] = {{.name = "foo"}, {.name = "foobar"}};
    ModuleRec mod = {.kernels = kernels, .kernel_count = 2};
    parse_module_params(".entry foobar() {} .entry foo (.param .u8 x, .param .u64 y) {}", &mod);
    CHECK(kernels[1].params && !kernels[1].param_count && kernels[0].param_count == 2);
    CHECK(kernels[0].params[1].offset == 8 && kernels[0].params[1].can_be_ptr);
    g_modules = malloc(sizeof(*g_modules));
    g_modules[0] = &mod;
    g_mod_count = 1;
    CudartRegisterFuncArgs reg = {.host_fun = 9, .device_name_ptr = (uintptr_t)"foo"};
    unix_register_func(&reg);
    CudartFuncAttrsArgs a = {.func = 9};
    reply = BS_ERR_NOT_FOUND;
    unix_func_get_attrs(&a);
    CHECK(a.cuda_err == BS_CUDA_ERROR_INVALID_DEVICE_FUNCTION && attrs == 1);
    reply = BS_OK;
    attrs = 0;
    unix_func_get_attrs(&a);
    a.num_regs = 0;
    unix_func_get_attrs(&a);
    CHECK(a.num_regs == 1 && attrs == 1);
    unix_register_func(&reg);
    unix_func_get_attrs(&a);
    CHECK(a.num_regs == 2);
    ++g_ipc.generation;
    unix_func_get_attrs(&a);
    CHECK(a.num_regs == 3);
    reset_client_state_locked(0);
    unix_func_get_attrs(&a);
    CHECK(a.num_regs == 4);
    g_mod_count = g_func_map_count = 0;
    free(kernels[0].params);
    free(kernels[1].params);
}

int main(void) {
    start_listener();
    CHECK(!bs_ipc_ensure_connected(&g_ipc));
    int peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0);
    g_initialized = 1;
    check_memory();
    check_queries();
    CHECK(!shutdown(peer, SHUT_WR));
    CHECK(!connection_live_locked(g_ipc.generation));
    unix_shutdown(NULL);
    expect_eof(peer);
    stop_listener();
    puts("PASS dedicated reuse, ordered fills, parameter layouts and query invalidation");
}
