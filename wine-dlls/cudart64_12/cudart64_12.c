#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "cudart_unixlib.h"

#define CUDARTAPI __stdcall
#define MemoryWineUnixFuncs 1000

typedef uint64_t unixlib_handle_t;
typedef LONG NTSTATUS;
typedef NTSTATUS (WINAPI *pfn_wine_unix_call_dispatcher)(unixlib_handle_t handle, unsigned int code, void *args);
typedef NTSTATUS (WINAPI *pfn_NtQueryVirtualMemory)(HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T);

static HINSTANCE g_hinst = NULL;
static unixlib_handle_t g_unix_handle = 0;
static pfn_wine_unix_call_dispatcher g_dispatcher = NULL;
static DWORD g_tls_err = TLS_OUT_OF_INDEXES;
static DWORD g_tls_cfg = TLS_OUT_OF_INDEXES;
static int g_cur_device = 0;
static unsigned int g_dev_flags = 0;
static size_t g_dev_limits[8] = { 1024, 8388608, 0, 128, 32768, 0, 0, 0 };
static CudartInitArgs g_cached_init;
static int g_init_done = 0;

typedef struct bs_dim3 {
    unsigned int x;
    unsigned int y;
    unsigned int z;
} bs_dim3;

typedef struct bs_cudaFuncAttributes {
    size_t sharedSizeBytes;
    size_t constSizeBytes;
    size_t localSizeBytes;
    int maxThreadsPerBlock;
    int numRegs;
    int ptxVersion;
    int binaryVersion;
    int cacheModeCA;
    int maxDynamicSharedSizeBytes;
    int preferredShmemCarveout;
    int clusterDimMustBeSet;
    int requiredClusterWidth;
    int requiredClusterHeight;
    int requiredClusterDepth;
    int clusterSchedulingPolicyPreference;
    int nonPortableClusterSizeAllowed;
    int reserved[16];
} bs_cudaFuncAttributes;

typedef struct bs_cudaChannelFormatDesc {
    int x;
    int y;
    int z;
    int w;
    int f; /* enum cudaChannelFormatKind: 0=Signed, 1=Unsigned, 2=Float, 3=None */
} bs_cudaChannelFormatDesc;

typedef struct bs_cudaResourceDesc {
    int resType; /* 0 = Array, 1 = MipmappedArray, 2 = Linear, 3 = Pitch2D */
    int pad;
    union {
        struct { void *array; } array;
        struct { void *mipmap; } mipmap;
        struct { void *devPtr; bs_cudaChannelFormatDesc desc; size_t sizeInBytes; } linear;
        struct { void *devPtr; bs_cudaChannelFormatDesc desc; size_t width; size_t height; size_t pitchInBytes; } pitch2D;
    } res;
} bs_cudaResourceDesc;

typedef struct CallConfigNode {
    bs_dim3 gridDim;
    bs_dim3 blockDim;
    size_t  sharedMem;
    void   *stream;
} CallConfigNode;

typedef struct CallConfigStack {
    CallConfigNode items[64];
    int            top;
} CallConfigStack;

static int unix_call(unsigned int op, void *args) {
    if (!g_dispatcher || !g_unix_handle) return 3; /* cudaErrorInitializationError */
    NTSTATUS st = g_dispatcher(g_unix_handle, op, args);
    return (st == 0) ? 0 : 999;
}

static void ensure_init_cached(void) {
    if (g_init_done) return;
    memset(&g_cached_init, 0, sizeof(g_cached_init));
    if (unix_call(CUDART_UNIX_INIT, &g_cached_init) == 0 && g_cached_init.cuda_err == 0) {
        g_init_done = 1;
    }
}

static int set_last_err(int err) {
    if (g_tls_err != TLS_OUT_OF_INDEXES) {
        TlsSetValue(g_tls_err, (LPVOID)(intptr_t)err);
    }
    return err;
}

static int get_last_err_val(int clear) {
    if (g_tls_err == TLS_OUT_OF_INDEXES) return 0;
    int val = (int)(intptr_t)TlsGetValue(g_tls_err);
    if (clear) TlsSetValue(g_tls_err, 0);
    return val;
}

static CallConfigStack *get_cfg_stack(void) {
    if (g_tls_cfg == TLS_OUT_OF_INDEXES) return NULL;
    CallConfigStack *s = (CallConfigStack *)TlsGetValue(g_tls_cfg);
    if (!s) {
        s = (CallConfigStack *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(CallConfigStack));
        TlsSetValue(g_tls_cfg, s);
    }
    return s;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        g_tls_err = TlsAlloc();
        g_tls_cfg = TlsAlloc();
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            pfn_NtQueryVirtualMemory p_qvm = (pfn_NtQueryVirtualMemory)(void *)GetProcAddress(ntdll, "NtQueryVirtualMemory");
            void **p_disp = (void **)(void *)GetProcAddress(ntdll, "__wine_unix_call_dispatcher");
            if (p_qvm && p_disp) {
                if (p_qvm((HANDLE)-1, (PVOID)hinst, MemoryWineUnixFuncs, &g_unix_handle, sizeof(g_unix_handle), NULL) == 0) {
                    g_dispatcher = (pfn_wine_unix_call_dispatcher)(*p_disp);
                }
            }
        }
    } else if (reason == DLL_THREAD_DETACH) {
        if (g_tls_cfg != TLS_OUT_OF_INDEXES) {
            CallConfigStack *s = (CallConfigStack *)TlsGetValue(g_tls_cfg);
            if (s) HeapFree(GetProcessHeap(), 0, s);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (!reserved && g_dispatcher && g_unix_handle) {
            unix_call(CUDART_UNIX_SHUTDOWN, NULL);
        }
        if (g_tls_err != TLS_OUT_OF_INDEXES) TlsFree(g_tls_err);
        if (g_tls_cfg != TLS_OUT_OF_INDEXES) TlsFree(g_tls_cfg);
    }
    return TRUE;
}

/* ---- Error & Version API ---- */

const char * CUDARTAPI cudaGetErrorName(int error) {
    switch (error) {
        case 0: return "cudaSuccess";
        case 1: return "cudaErrorInvalidValue";
        case 2: return "cudaErrorMemoryAllocation";
        case 3: return "cudaErrorInitializationError";
        case 4: return "cudaErrorCudartUnloading";
        case 98: return "cudaErrorInvalidDeviceFunction";
        case 100: return "cudaErrorNoDevice";
        case 101: return "cudaErrorInvalidDevice";
        case 400: return "cudaErrorInvalidResourceHandle";
        case 600: return "cudaErrorNotReady";
        case 719: return "cudaErrorLaunchFailure";
        case 801: return "cudaErrorNotSupported";
        default: return "cudaErrorUnknown";
    }
}

const char * CUDARTAPI cudaGetErrorString(int error) {
    switch (error) {
        case 0: return "no error";
        case 1: return "invalid argument";
        case 2: return "out of memory";
        case 3: return "initialization error";
        case 98: return "invalid device function";
        case 100: return "no CUDA-capable device is detected";
        case 101: return "invalid device ordinal";
        case 400: return "invalid resource handle";
        case 600: return "device not ready";
        case 719: return "unspecified launch failure";
        case 801: return "operation not supported";
        default: return "unknown error";
    }
}

int CUDARTAPI cudaGetLastError(void) { return get_last_err_val(1); }
int CUDARTAPI cudaPeekAtLastError(void) { return get_last_err_val(0); }
int CUDARTAPI cudaDriverGetVersion(int *driverVersion) {
    if (!driverVersion) return set_last_err(1);
    *driverVersion = 12040;
    return 0;
}
int CUDARTAPI cudaRuntimeGetVersion(int *runtimeVersion) {
    if (!runtimeVersion) return set_last_err(1);
    *runtimeVersion = 12040;
    return 0;
}

/* ---- Device Management ---- */

int CUDARTAPI cudaGetDeviceCount(int *count) {
    if (!count) return set_last_err(1);
    ensure_init_cached();
    *count = g_init_done ? 1 : 1;
    return 0;
}

int CUDARTAPI cudaGetDevice(int *device) {
    if (!device) return set_last_err(1);
    *device = g_cur_device;
    return 0;
}

int CUDARTAPI cudaSetDevice(int device) {
    if (device != 0) return set_last_err(101);
    ensure_init_cached();
    g_cur_device = device;
    return 0;
}

int CUDARTAPI cudaSetDeviceFlags(unsigned int flags) {
    g_dev_flags = flags;
    return 0;
}

int CUDARTAPI cudaDeviceReset(void) {
    unix_call(CUDART_UNIX_DEVICE_RESET, NULL);
    g_init_done = 0;
    return 0;
}

int CUDARTAPI cudaDeviceSynchronize(void) {
    CudartStreamArgs a = {0, 0, 0};
    unix_call(CUDART_UNIX_DEVICE_SYNC, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaThreadSynchronize(void) {
    return cudaDeviceSynchronize();
}

int CUDARTAPI cudaDeviceSetLimit(int limit, size_t value) {
    if (limit >= 0 && limit < 8) g_dev_limits[limit] = value;
    return 0;
}

int CUDARTAPI cudaDeviceGetLimit(size_t *pValue, int limit) {
    if (!pValue || limit < 0 || limit >= 8) return set_last_err(1);
    *pValue = g_dev_limits[limit];
    return 0;
}

int CUDARTAPI cudaDeviceGetAttribute(int *value, int attr, int device) {
    if (!value) return set_last_err(1);
    if (device != 0) return set_last_err(101);
    ensure_init_cached();
    int max_thr = g_cached_init.max_threads_per_block ? (int)g_cached_init.max_threads_per_block : 1024;
    int max_smem = g_cached_init.max_threadgroup_mem ? (int)g_cached_init.max_threadgroup_mem : 32768;
    int mp = g_cached_init.mp_count ? (int)g_cached_init.mp_count : 40;
    switch (attr) {
        case 1: *value = max_thr; break;           /* cudaDevAttrMaxThreadsPerBlock */
        case 2: case 3: *value = max_thr; break;   /* MaxBlockDimX/Y */
        case 4: *value = 64; break;                /* MaxBlockDimZ */
        case 5: *value = 2147483647; break;        /* MaxGridDimX */
        case 6: case 7: *value = 65535; break;     /* MaxGridDimY/Z */
        case 8: *value = max_smem; break;          /* MaxSharedMemoryPerBlock */
        case 9: *value = 65536; break;             /* TotalConstantMemory */
        case 10: *value = 32; break;               /* WarpSize */
        case 11: *value = 2147483647; break;       /* MaxPitch */
        case 12: *value = 65536; break;            /* MaxRegistersPerBlock */
        case 13: *value = 1500000; break;          /* ClockRate kHz */
        case 14: *value = 512; break;              /* TextureAlignment */
        case 15: *value = 1; break;                /* GpuOverlap */
        case 16: *value = mp; break;               /* MultiProcessorCount */
        case 17: *value = 0; break;                /* KernelExecTimeout */
        case 18: *value = 1; break;                /* Integrated (Apple Silicon Unified) */
        case 19: *value = 1; break;                /* CanMapHostMemory */
        case 20: *value = 0; break;                /* ComputeMode Default */
        case 31: *value = 1; break;                /* ConcurrentKernels */
        case 36: *value = 2500000; break;          /* MemoryClockRate kHz */
        case 37: *value = 512; break;              /* MemoryBusWidth */
        case 38: *value = 32 * 1024 * 1024; break; /* L2CacheSize */
        case 39: *value = max_thr * 2; break;      /* MaxThreadsPerMultiProcessor */
        case 41: *value = 1; break;                /* UnifiedAddressing */
        case 51: *value = 32; break;               /* TexturePitchAlignment */
        case 75: *value = 8; break;                /* ComputeCapabilityMajor (sm_89) */
        case 76: *value = 9; break;                /* ComputeCapabilityMinor */
        case 81: *value = max_smem; break;         /* MaxSharedMemoryPerMultiprocessor */
        case 83: *value = 1; break;                /* ManagedMemory */
        case 89: *value = 1; break;                /* ConcurrentManagedAccess */
        case 97: *value = max_smem; break;         /* MaxSharedMemoryPerBlockOptin */
        default: *value = 0; break;
    }
    return 0;
}

static void fill_device_prop_common(uint8_t *p, size_t sz) {
    ensure_init_cached();
    memset(p, 0, sz);
    const char *dname = g_cached_init.device_name[0] ? g_cached_init.device_name : "Apple Silicon Metal GPU";
    memcpy((char *)p, dname, strlen(dname) < 255 ? strlen(dname) + 1 : 255);
    /* uuid[16] at +0x100 */
    p[0x100] = 0x42; p[0x101] = 0x53; p[0x102] = 0x4d; p[0x103] = 0x54;

    uint64_t total_mem = g_cached_init.total_global_mem ? g_cached_init.total_global_mem : (32ull << 30);
    uint64_t smem = g_cached_init.max_threadgroup_mem ? g_cached_init.max_threadgroup_mem : 32768ull;
    uint32_t max_thr = g_cached_init.max_threads_per_block ? g_cached_init.max_threads_per_block : 1024u;
    uint32_t mp = g_cached_init.mp_count ? g_cached_init.mp_count : 40u;

    /* Verified offsets against ExtractedApp/cudart64_12.dll */
    *(uint64_t *)(p + 0x120) = total_mem;
    *(uint64_t *)(p + 0x128) = smem;       /* sharedMemPerBlock */
    *(int32_t  *)(p + 0x130) = 65536;      /* regsPerBlock */
    *(int32_t  *)(p + 0x134) = 32;         /* warpSize */
    *(uint64_t *)(p + 0x138) = 2147483647; /* memPitch */
    *(int32_t  *)(p + 0x140) = (int32_t)max_thr;
    *(int32_t  *)(p + 0x144) = (int32_t)max_thr;
    *(int32_t  *)(p + 0x148) = (int32_t)max_thr;
    *(int32_t  *)(p + 0x14c) = 64;
    *(int32_t  *)(p + 0x150) = 2147483647;
    *(int32_t  *)(p + 0x154) = 65535;
    *(int32_t  *)(p + 0x158) = 65535;
    if (sz >= 0x160) *(int32_t *)(p + 0x15c) = 1500000;
    *(uint64_t *)(p + 0x160) = 65536;      /* totalConstMem */
    *(int32_t  *)(p + 0x168) = 8;          /* major */
    *(int32_t  *)(p + 0x16c) = 9;          /* minor */
    *(uint64_t *)(p + 0x170) = 512;        /* textureAlignment */
    *(uint64_t *)(p + 0x178) = 32;         /* texturePitchAlignment */
    if (sz >= 0x2c0) {
        *(int32_t *)(p + 0x180) = 1;       /* deviceOverlap */
        *(int32_t *)(p + 0x184) = (int32_t)mp; /* multiProcessorCount */
        *(int32_t *)(p + 0x18c) = 1;       /* integrated */
        *(int32_t *)(p + 0x190) = 1;       /* canMapHostMemory */
        *(int32_t *)(p + 0x1ac) = 1500000; /* clockRate (v2) */
        *(int32_t *)(p + 0x238) = 1;       /* concurrentKernels */
        *(int32_t *)(p + 0x254) = 1;       /* tccDriver=0/asyncEngine */
        *(int32_t *)(p + 0x25c) = 1;       /* unifiedAddressing */
        *(int32_t *)(p + 0x260) = 2500000; /* memoryClockRate */
        *(int32_t *)(p + 0x264) = 512;     /* memoryBusWidth */
        *(int32_t *)(p + 0x268) = 32 * 1024 * 1024; /* l2CacheSize */
        *(int32_t *)(p + 0x270) = (int32_t)(max_thr * 2); /* maxThreadsPerMultiProcessor */
        *(uint64_t *)(p + 0x280) = smem;   /* sharedMemPerMultiprocessor */
        *(int32_t *)(p + 0x28c) = 1;       /* managedMemory */
        *(int32_t *)(p + 0x2a4) = 1;       /* concurrentManagedAccess */
        *(uint64_t *)(p + 0x2b8) = smem;   /* sharedMemPerBlockOptin */
    }
}

int CUDARTAPI cudaGetDeviceProperties(void *prop, int device) {
    if (!prop) return set_last_err(1);
    if (device != 0) return set_last_err(101);
    fill_device_prop_common((uint8_t *)prop, 728);
    return 0;
}

int CUDARTAPI cudaGetDeviceProperties_v2(void *prop, int device) {
    if (!prop) return set_last_err(1);
    if (device != 0) return set_last_err(101);
    fill_device_prop_common((uint8_t *)prop, 792);
    return 0;
}

/* ---- Fatbin / Module Registration ---- */

void ** CUDARTAPI __cudaRegisterFatBinary(void *fatCubin) {
    CudartRegisterFatbinArgs a = { (uint64_t)(uintptr_t)fatCubin, 0, 0, 0 };
    unix_call(CUDART_UNIX_REGISTER_FATBIN, &a);
    uint64_t *handle = (uint64_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(uint64_t));
    if (handle) *handle = a.fatbin_handle;
    return (void **)handle;
}

void CUDARTAPI __cudaRegisterFatBinaryEnd(void **fatCubinHandle) {
    (void)fatCubinHandle;
}

void CUDARTAPI __cudaUnregisterFatBinary(void **fatCubinHandle) {
    if (!fatCubinHandle) return;
    CudartUnregisterFatbinArgs a = { *(uint64_t *)fatCubinHandle };
    unix_call(CUDART_UNIX_UNREGISTER_FATBIN, &a);
    HeapFree(GetProcessHeap(), 0, fatCubinHandle);
}

void CUDARTAPI __cudaRegisterFunction(
    void **fatCubinHandle, const char *hostFun, char *deviceFun,
    const char *deviceName, int thread_limit, void *tid, void *bid,
    bs_dim3 *bDim, bs_dim3 *gDim, int *wSize
) {
    (void)deviceFun; (void)thread_limit; (void)tid; (void)bid; (void)bDim; (void)gDim; (void)wSize;
    if (!fatCubinHandle || !hostFun || !deviceName) return;
    CudartRegisterFuncArgs a;
    memset(&a, 0, sizeof(a));
    a.fatbin_handle = *(uint64_t *)fatCubinHandle;
    a.host_fun = (uint64_t)(uintptr_t)hostFun;
    a.device_name_ptr = (uint64_t)(uintptr_t)deviceName;
    unix_call(CUDART_UNIX_REGISTER_FUNC, &a);
}

void CUDARTAPI __cudaRegisterVar(
    void **fatCubinHandle, char *hostVar, char *deviceAddress,
    const char *deviceName, int ext, size_t size, int constant, int global
) {
    (void)deviceAddress;
    if (!fatCubinHandle || !hostVar || !deviceName) return;
    CudartRegisterVarArgs a;
    memset(&a, 0, sizeof(a));
    a.fatbin_handle = *(uint64_t *)fatCubinHandle;
    a.host_var = (uint64_t)(uintptr_t)hostVar;
    a.device_name_ptr = (uint64_t)(uintptr_t)deviceName;
    a.size_bytes = (uint64_t)size;
    a.ext = ext;
    a.is_constant = constant;
    a.is_global = global;
    unix_call(CUDART_UNIX_REGISTER_VAR, &a);
}

/* ---- Call Config & Launch ---- */

unsigned int CUDARTAPI __cudaPushCallConfiguration(bs_dim3 gridDim, bs_dim3 blockDim, size_t sharedMem, void *stream) {
    CallConfigStack *s = get_cfg_stack();
    if (!s || s->top >= 64) return 1;
    s->items[s->top].gridDim = gridDim;
    s->items[s->top].blockDim = blockDim;
    s->items[s->top].sharedMem = sharedMem;
    s->items[s->top].stream = stream;
    s->top++;
    return 0;
}

int CUDARTAPI __cudaPopCallConfiguration(bs_dim3 *gridDim, bs_dim3 *blockDim, size_t *sharedMem, void **stream) {
    CallConfigStack *s = get_cfg_stack();
    if (!s || s->top <= 0) return set_last_err(1);
    s->top--;
    if (gridDim) *gridDim = s->items[s->top].gridDim;
    if (blockDim) *blockDim = s->items[s->top].blockDim;
    if (sharedMem) *sharedMem = s->items[s->top].sharedMem;
    if (stream) *stream = s->items[s->top].stream;
    return 0;
}

int CUDARTAPI cudaLaunchKernel(const void *func, bs_dim3 gridDim, bs_dim3 blockDim, void **args, size_t sharedMem, void *stream) {
    if (!func) return set_last_err(98);
    CudartLaunchArgs a;
    memset(&a, 0, sizeof(a));
    a.func = (uint64_t)(uintptr_t)func;
    a.grid_x = gridDim.x; a.grid_y = gridDim.y; a.grid_z = gridDim.z;
    a.block_x = blockDim.x; a.block_y = blockDim.y; a.block_z = blockDim.z;
    a.shared_mem_bytes = (uint64_t)sharedMem;
    a.stream_handle = (uint64_t)(uintptr_t)stream;
    a.args_ptr = (uint64_t)(uintptr_t)args;
    unix_call(CUDART_UNIX_LAUNCH_KERNEL, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI __cudaLaunchKernel(const void *func, bs_dim3 gridDim, bs_dim3 blockDim, void **args, size_t sharedMem, void *stream) {
    return cudaLaunchKernel(func, gridDim, blockDim, args, sharedMem, stream);
}

int CUDARTAPI cudaFuncGetAttributes(bs_cudaFuncAttributes *attr, const void *func) {
    if (!attr || !func) return set_last_err(1);
    memset(attr, 0, sizeof(*attr));
    CudartFuncAttrsArgs a;
    memset(&a, 0, sizeof(a));
    a.func = (uint64_t)(uintptr_t)func;
    unix_call(CUDART_UNIX_FUNC_GET_ATTRS, &a);
    if (a.cuda_err) return set_last_err(a.cuda_err);
    attr->sharedSizeBytes = (size_t)a.shared_size_bytes;
    attr->constSizeBytes = (size_t)a.const_size_bytes;
    attr->localSizeBytes = (size_t)a.local_size_bytes;
    attr->maxThreadsPerBlock = a.max_threads_per_block;
    attr->numRegs = a.num_regs;
    attr->ptxVersion = a.ptx_version;
    attr->binaryVersion = a.binary_version;
    attr->maxDynamicSharedSizeBytes = a.max_dyn_shared_bytes;
    return 0;
}

int CUDARTAPI cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(
    int *numBlocks, const void *func, int blockSize, size_t dynamicSMemSize, unsigned int flags
) {
    if (!numBlocks || !func) return set_last_err(1);
    CudartOccupancyArgs a = { (uint64_t)(uintptr_t)func, (uint64_t)dynamicSMemSize, blockSize, flags, 0, 0 };
    unix_call(CUDART_UNIX_OCCUPANCY, &a);
    *numBlocks = a.num_blocks;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaOccupancyMaxActiveBlocksPerMultiprocessor(
    int *numBlocks, const void *func, int blockSize, size_t dynamicSMemSize
) {
    return cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(numBlocks, func, blockSize, dynamicSMemSize, 0);
}

/* ---- Memory Management ---- */

int CUDARTAPI cudaMalloc(void **devPtr, size_t size) {
    if (!devPtr) return set_last_err(1);
    CudartAllocArgs a = { (uint64_t)size, 0, 0, 0 };
    unix_call(CUDART_UNIX_ALLOC, &a);
    *devPtr = (void *)(uintptr_t)a.ptr;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMallocManaged(void **devPtr, size_t size, unsigned int flags) {
    (void)flags;
    return cudaMalloc(devPtr, size);
}

int CUDARTAPI cudaMallocHost(void **ptr, size_t size) {
    return cudaMalloc(ptr, size);
}

int CUDARTAPI cudaHostAlloc(void **pHost, size_t size, unsigned int flags) {
    (void)flags;
    return cudaMalloc(pHost, size);
}

int CUDARTAPI cudaMallocPitch(void **devPtr, size_t *pitch, size_t width, size_t height) {
    if (!devPtr || !pitch) return set_last_err(1);
    size_t aligned_w = ((width + 511) / 512) * 512;
    if (aligned_w == 0) aligned_w = 512;
    *pitch = aligned_w;
    return cudaMalloc(devPtr, aligned_w * (height ? height : 1));
}

int CUDARTAPI cudaFree(void *devPtr) {
    if (!devPtr) return 0;
    CudartFreeArgs a = { (uint64_t)(uintptr_t)devPtr, 0, 0 };
    unix_call(CUDART_UNIX_FREE, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaFreeHost(void *ptr) {
    return cudaFree(ptr);
}

int CUDARTAPI cudaHostRegister(void *ptr, size_t size, unsigned int flags) {
    if (!ptr || size == 0) return set_last_err(1);
    CudartHostRegArgs a = { (uint64_t)(uintptr_t)ptr, (uint64_t)size, flags, 0, 0 };
    unix_call(CUDART_UNIX_HOST_REGISTER, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaHostUnregister(void *ptr) {
    if (!ptr) return set_last_err(1);
    CudartHostRegArgs a = { (uint64_t)(uintptr_t)ptr, 0, 0, 0, 0 };
    unix_call(CUDART_UNIX_HOST_UNREGISTER, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaHostGetDevicePointer(void **pDevice, void *pHost, unsigned int flags) {
    (void)flags;
    if (!pDevice || !pHost) return set_last_err(1);
    CudartHostRegArgs a = { (uint64_t)(uintptr_t)pHost, 0, 0, 0, 0 };
    unix_call(CUDART_UNIX_HOST_GET_DEVPTR, &a);
    *pDevice = (void *)(uintptr_t)a.dev_ptr;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemGetInfo(size_t *freeMem, size_t *totalMem) {
    CudartMemInfoArgs a = {0, 0, 0, 0};
    unix_call(CUDART_UNIX_MEM_INFO, &a);
    if (freeMem) *freeMem = (size_t)a.free_bytes;
    if (totalMem) *totalMem = (size_t)a.total_bytes;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpy(void *dst, const void *src, size_t count, int kind) {
    if (count == 0) return 0;
    if (!dst || !src) return set_last_err(1);
    CudartMemcpyArgs a = { (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src, (uint64_t)count, 0, kind, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpyAsync(void *dst, const void *src, size_t count, int kind, void *stream) {
    if (count == 0) return 0;
    if (!dst || !src) return set_last_err(1);
    CudartMemcpyArgs a = { (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src, (uint64_t)count, (uint64_t)(uintptr_t)stream, kind, 1, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpy2D(void *dst, size_t dpitch, const void *src, size_t spitch, size_t width, size_t height, int kind) {
    if (width == 0 || height == 0) return 0;
    if (!dst || !src) return set_last_err(1);
    CudartMemcpy2DArgs a = { (uint64_t)(uintptr_t)dst, dpitch, (uint64_t)(uintptr_t)src, spitch, width, height, 0, kind, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_2D, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpy2DAsync(void *dst, size_t dpitch, const void *src, size_t spitch, size_t width, size_t height, int kind, void *stream) {
    if (width == 0 || height == 0) return 0;
    if (!dst || !src) return set_last_err(1);
    CudartMemcpy2DArgs a = { (uint64_t)(uintptr_t)dst, dpitch, (uint64_t)(uintptr_t)src, spitch, width, height, (uint64_t)(uintptr_t)stream, kind, 1, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_2D, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpyToSymbol(const void *symbol, const void *src, size_t count, size_t offset, int kind) {
    if (!symbol || !src) return set_last_err(1);
    CudartMemcpySymbolArgs a = { (uint64_t)(uintptr_t)symbol, (uint64_t)(uintptr_t)src, (uint64_t)count, (uint64_t)offset, 0, kind, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_TO_SYMBOL, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpyToSymbolAsync(const void *symbol, const void *src, size_t count, size_t offset, int kind, void *stream) {
    if (!symbol || !src) return set_last_err(1);
    CudartMemcpySymbolArgs a = { (uint64_t)(uintptr_t)symbol, (uint64_t)(uintptr_t)src, (uint64_t)count, (uint64_t)offset, (uint64_t)(uintptr_t)stream, kind, 1, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_TO_SYMBOL, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpyFromSymbol(void *dst, const void *symbol, size_t count, size_t offset, int kind) {
    (void)dst; (void)symbol; (void)count; (void)offset; (void)kind;
    return set_last_err(801);
}

int CUDARTAPI cudaMemset(void *devPtr, int value, size_t count) {
    if (count == 0) return 0;
    if (!devPtr) return set_last_err(1);
    CudartMemsetArgs a = { (uint64_t)(uintptr_t)devPtr, (uint64_t)count, 0, value, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMSET, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemsetAsync(void *devPtr, int value, size_t count, void *stream) {
    if (count == 0) return 0;
    if (!devPtr) return set_last_err(1);
    CudartMemsetArgs a = { (uint64_t)(uintptr_t)devPtr, (uint64_t)count, (uint64_t)(uintptr_t)stream, value, 1, 0, 0 };
    unix_call(CUDART_UNIX_MEMSET, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

/* ---- Streams & Events ---- */

int CUDARTAPI cudaStreamCreate(void **pStream) {
    if (!pStream) return set_last_err(1);
    CudartStreamArgs a = {0, 0, 0};
    unix_call(CUDART_UNIX_STREAM_CREATE, &a);
    *pStream = (void *)(uintptr_t)a.stream_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaStreamCreateWithFlags(void **pStream, unsigned int flags) {
    if (!pStream) return set_last_err(1);
    CudartStreamArgs a = {0, flags, 0};
    unix_call(CUDART_UNIX_STREAM_CREATE, &a);
    *pStream = (void *)(uintptr_t)a.stream_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaStreamDestroy(void *stream) {
    CudartStreamArgs a = { (uint64_t)(uintptr_t)stream, 0, 0 };
    unix_call(CUDART_UNIX_STREAM_DESTROY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaStreamSynchronize(void *stream) {
    CudartStreamArgs a = { (uint64_t)(uintptr_t)stream, 0, 0 };
    unix_call(CUDART_UNIX_STREAM_SYNC, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaStreamWaitEvent(void *stream, void *event, unsigned int flags) {
    CudartStreamWaitEventArgs a = { (uint64_t)(uintptr_t)stream, (uint64_t)(uintptr_t)event, flags, 0 };
    unix_call(CUDART_UNIX_STREAM_WAIT_EVENT, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventCreate(void **event) {
    if (!event) return set_last_err(1);
    CudartEventArgs a = {0, 0, 0, 0};
    unix_call(CUDART_UNIX_EVENT_CREATE, &a);
    *event = (void *)(uintptr_t)a.event_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventCreateWithFlags(void **event, unsigned int flags) {
    if (!event) return set_last_err(1);
    CudartEventArgs a = {0, 0, flags, 0};
    unix_call(CUDART_UNIX_EVENT_CREATE, &a);
    *event = (void *)(uintptr_t)a.event_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventDestroy(void *event) {
    if (!event) return 0;
    CudartEventArgs a = { (uint64_t)(uintptr_t)event, 0, 0, 0 };
    unix_call(CUDART_UNIX_EVENT_DESTROY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventRecord(void *event, void *stream) {
    if (!event) return set_last_err(400);
    CudartEventArgs a = { (uint64_t)(uintptr_t)event, (uint64_t)(uintptr_t)stream, 0, 0 };
    unix_call(CUDART_UNIX_EVENT_RECORD, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventSynchronize(void *event) {
    if (!event) return set_last_err(400);
    CudartEventArgs a = { (uint64_t)(uintptr_t)event, 0, 0, 0 };
    unix_call(CUDART_UNIX_EVENT_SYNC, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaEventQuery(void *event) {
    if (!event) return set_last_err(400);
    CudartEventArgs a = { (uint64_t)(uintptr_t)event, 0, 0, 0 };
    unix_call(CUDART_UNIX_EVENT_QUERY, &a);
    return a.cuda_err; /* 600 = cudaErrorNotReady without setting sticky error */
}

int CUDARTAPI cudaEventElapsedTime(float *ms, void *start, void *end) {
    if (!ms || !start || !end) return set_last_err(1);
    CudartEventElapsedArgs a = { (uint64_t)(uintptr_t)start, (uint64_t)(uintptr_t)end, 0.0f, 0 };
    unix_call(CUDART_UNIX_EVENT_ELAPSED, &a);
    *ms = a.elapsed_ms;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

/* ---- Arrays, Surfaces, and OpenGL Interop Staging ---- */

bs_cudaChannelFormatDesc CUDARTAPI cudaCreateChannelDesc(int x, int y, int z, int w, int f) {
    bs_cudaChannelFormatDesc d = { x, y, z, w, f };
    return d;
}

int CUDARTAPI cudaGetChannelDesc(bs_cudaChannelFormatDesc *desc, const void *array) {
    (void)array;
    if (!desc) return set_last_err(1);
    desc->x = 32; desc->y = 0; desc->z = 0; desc->w = 0; desc->f = 1;
    return 0;
}

int CUDARTAPI cudaMallocArray(void **array, const bs_cudaChannelFormatDesc *desc, size_t width, size_t height, unsigned int flags) {
    if (!array || !desc) return set_last_err(1);
    uint32_t eb = (uint32_t)((desc->x + desc->y + desc->z + desc->w) / 8);
    if (eb == 0) eb = 4;
    uint32_t ch = (desc->x > 0) + (desc->y > 0) + (desc->z > 0) + (desc->w > 0);
    uint32_t fk = (desc->f == 2) ? 2u : (eb == 1 ? 0u : (eb == 2 ? 1u : 4u));
    CudartArrayAllocArgs a = { 0, (uint32_t)width, (uint32_t)(height ? height : 1), 1u, eb, ch ? ch : 1u, fk, flags, 0 };
    unix_call(CUDART_UNIX_ARRAY_ALLOC, &a);
    *array = (void *)(uintptr_t)a.array_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

typedef struct bs_cudaExtent { size_t width; size_t height; size_t depth; } bs_cudaExtent;
int CUDARTAPI cudaMalloc3DArray(void **array, const bs_cudaChannelFormatDesc *desc, bs_cudaExtent extent, unsigned int flags) {
    if (!array || !desc) return set_last_err(1);
    uint32_t eb = (uint32_t)((desc->x + desc->y + desc->z + desc->w) / 8);
    if (eb == 0) eb = 4;
    uint32_t ch = (desc->x > 0) + (desc->y > 0) + (desc->z > 0) + (desc->w > 0);
    CudartArrayAllocArgs a = { 0, (uint32_t)extent.width, (uint32_t)(extent.height ? extent.height : 1), (uint32_t)(extent.depth ? extent.depth : 1), eb, ch ? ch : 1u, 4u, flags, 0 };
    unix_call(CUDART_UNIX_ARRAY_ALLOC, &a);
    *array = (void *)(uintptr_t)a.array_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaFreeArray(void *array) {
    if (!array) return 0;
    CudartArrayFreeArgs a = { (uint64_t)(uintptr_t)array, 0, 0 };
    unix_call(CUDART_UNIX_ARRAY_FREE, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpyToArray(void *dst, size_t wOffset, size_t hOffset, const void *src, size_t count, int kind) {
    if (!dst || !src) return set_last_err(1);
    CudartArrayCopyArgs a = { (uint64_t)(uintptr_t)dst, wOffset, hOffset, (uint64_t)(uintptr_t)src, count, count, 1, 0, kind, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_TO_ARRAY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpy2DToArray(void *dst, size_t wOffset, size_t hOffset, const void *src, size_t spitch, size_t width, size_t height, int kind) {
    if (!dst || !src) return set_last_err(1);
    CudartArrayCopyArgs a = { (uint64_t)(uintptr_t)dst, wOffset, hOffset, (uint64_t)(uintptr_t)src, spitch, width, height, 0, kind, 0, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_2D_ARRAY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaMemcpy2DToArrayAsync(void *dst, size_t wOffset, size_t hOffset, const void *src, size_t spitch, size_t width, size_t height, int kind, void *stream) {
    if (!dst || !src) return set_last_err(1);
    CudartArrayCopyArgs a = { (uint64_t)(uintptr_t)dst, wOffset, hOffset, (uint64_t)(uintptr_t)src, spitch, width, height, (uint64_t)(uintptr_t)stream, kind, 1, 0, 0 };
    unix_call(CUDART_UNIX_MEMCPY_2D_ARRAY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaCreateSurfaceObject(uint64_t *pSurfObject, const bs_cudaResourceDesc *pResDesc) {
    if (!pSurfObject || !pResDesc) return set_last_err(1);
    uint64_t arr = (pResDesc->resType == 0) ? (uint64_t)(uintptr_t)pResDesc->res.array.array : 0;
    CudartSurfaceCreateArgs a = { arr, 0, pResDesc->resType, 0 };
    unix_call(CUDART_UNIX_SURFACE_CREATE, &a);
    *pSurfObject = a.surf_handle;
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaDestroySurfaceObject(uint64_t surfObject) {
    if (!surfObject) return 0;
    CudartSurfaceDestroyArgs a = { surfObject, 0, 0 };
    unix_call(CUDART_UNIX_SURFACE_DESTROY, &a);
    return a.cuda_err ? set_last_err(a.cuda_err) : 0;
}

int CUDARTAPI cudaGetSurfaceObjectResourceDesc(bs_cudaResourceDesc *pResDesc, uint64_t surfObject) {
    if (!pResDesc) return set_last_err(1);
    memset(pResDesc, 0, sizeof(*pResDesc));
    pResDesc->res.array.array = (void *)(uintptr_t)surfObject;
    return 0;
}

/* OpenGL Interop staging objects backed by Unified Memory arrays */
typedef struct GraphicsRes {
    void *array;
    void *dev_ptr;
    size_t size_bytes;
} GraphicsRes;

int CUDARTAPI cudaGraphicsGLRegisterImage(void **resource, unsigned int image, unsigned int target, unsigned int flags) {
    (void)image; (void)target; (void)flags;
    if (!resource) return set_last_err(1);
    GraphicsRes *gr = (GraphicsRes *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(GraphicsRes));
    bs_cudaChannelFormatDesc desc = cudaCreateChannelDesc(8, 8, 8, 8, 1);
    cudaMallocArray(&gr->array, &desc, 2048, 2048, 0);
    *resource = gr;
    return 0;
}

int CUDARTAPI cudaGraphicsGLRegisterBuffer(void **resource, unsigned int buffer, unsigned int flags) {
    (void)buffer; (void)flags;
    if (!resource) return set_last_err(1);
    GraphicsRes *gr = (GraphicsRes *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(GraphicsRes));
    gr->size_bytes = 4096;
    cudaMalloc(&gr->dev_ptr, gr->size_bytes);
    *resource = gr;
    return 0;
}

int CUDARTAPI cudaGraphicsUnregisterResource(void *resource) {
    if (!resource) return 0;
    GraphicsRes *gr = (GraphicsRes *)resource;
    if (gr->array) cudaFreeArray(gr->array);
    if (gr->dev_ptr) cudaFree(gr->dev_ptr);
    HeapFree(GetProcessHeap(), 0, gr);
    return 0;
}

int CUDARTAPI cudaGraphicsMapResources(int count, void **resources, void *stream) {
    (void)count; (void)resources; (void)stream;
    return 0;
}

int CUDARTAPI cudaGraphicsUnmapResources(int count, void **resources, void *stream) {
    (void)count; (void)resources; (void)stream;
    return cudaStreamSynchronize(stream);
}

int CUDARTAPI cudaGraphicsSubResourceGetMappedArray(void **array, void *resource, unsigned int arrayIndex, unsigned int mipLevel) {
    (void)arrayIndex; (void)mipLevel;
    if (!array || !resource) return set_last_err(1);
    *array = ((GraphicsRes *)resource)->array;
    return *array ? 0 : set_last_err(400);
}

int CUDARTAPI cudaGraphicsResourceGetMappedPointer(void **devPtr, size_t *size, void *resource) {
    if (!devPtr || !resource) return set_last_err(1);
    GraphicsRes *gr = (GraphicsRes *)resource;
    *devPtr = gr->dev_ptr;
    if (size) *size = gr->size_bytes;
    return gr->dev_ptr ? 0 : set_last_err(400);
}
