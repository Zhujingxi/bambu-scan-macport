#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    NVML_SUCCESS = 0,
    NVML_ERROR_INVALID_ARGUMENT = 2,
    NVML_ERROR_NOT_FOUND = 6,
    NVML_ERROR_INSUFFICIENT_SIZE = 7
} nvmlReturn_t;

typedef struct nvmlDevice_st *nvmlDevice_t;

typedef struct {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
} nvmlMemory_t;

/* Reported driver version >= 570.65 so SceneRenderer's GPU driver check passes
 * on Apple Silicon Macs without triggering the "graphics driver is too old" modal. */
static const char kDriverVersion[] = "572.60";

static nvmlReturn_t copy_str(char *dst, unsigned int len, const char *src) {
    size_t n;
    if (!dst || len == 0) return NVML_ERROR_INVALID_ARGUMENT;
    n = strlen(src);
    if (n + 1 > (size_t)len) {
        memcpy(dst, src, len - 1);
        dst[len - 1] = '\0';
        return NVML_ERROR_INSUFFICIENT_SIZE;
    }
    memcpy(dst, src, n + 1);
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlInit_v2(void) {
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlInit(void) {
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlInitWithFlags(unsigned int flags) {
    (void)flags;
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlShutdown(void) {
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlSystemGetDriverVersion(char *version, unsigned int length) {
    return copy_str(version, length, kDriverVersion);
}

nvmlReturn_t __cdecl nvmlSystemGetCudaDriverVersion(int *cudaDriverVersion) {
    if (!cudaDriverVersion) return NVML_ERROR_INVALID_ARGUMENT;
    *cudaDriverVersion = 12080;
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlSystemGetCudaDriverVersion_v2(int *cudaDriverVersion) {
    return nvmlSystemGetCudaDriverVersion(cudaDriverVersion);
}

nvmlReturn_t __cdecl nvmlDeviceGetCount_v2(unsigned int *deviceCount) {
    if (!deviceCount) return NVML_ERROR_INVALID_ARGUMENT;
    *deviceCount = 1;
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlDeviceGetCount(unsigned int *deviceCount) {
    return nvmlDeviceGetCount_v2(deviceCount);
}

nvmlReturn_t __cdecl nvmlDeviceGetHandleByIndex_v2(unsigned int index, nvmlDevice_t *device) {
    if (!device) return NVML_ERROR_INVALID_ARGUMENT;
    if (index != 0) return NVML_ERROR_NOT_FOUND;
    *device = (nvmlDevice_t)(uintptr_t)1;
    return NVML_SUCCESS;
}

nvmlReturn_t __cdecl nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device) {
    return nvmlDeviceGetHandleByIndex_v2(index, device);
}

nvmlReturn_t __cdecl nvmlDeviceGetName(nvmlDevice_t device, char *name, unsigned int length) {
    if (!device) return NVML_ERROR_INVALID_ARGUMENT;
    return copy_str(name, length, "Apple Silicon");
}

nvmlReturn_t __cdecl nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory) {
    MEMORYSTATUSEX ms;
    unsigned long long total = 24ULL * 1024ULL * 1024ULL * 1024ULL;
    unsigned long long avail = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    if (!device || !memory) return NVML_ERROR_INVALID_ARGUMENT;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        unsigned long long floor_avail = (ms.ullTotalPhys * 65ULL) / 100ULL;
        total = ms.ullTotalPhys;
        avail = ms.ullAvailPhys > floor_avail ? ms.ullAvailPhys : floor_avail;
        if (avail > total) avail = total;
    }
    memory->total = total;
    memory->free = avail;
    memory->used = total - avail;
    return NVML_SUCCESS;
}

const char * __cdecl nvmlErrorString(nvmlReturn_t result) {
    switch (result) {
        case NVML_SUCCESS: return "Success";
        case NVML_ERROR_INVALID_ARGUMENT: return "Invalid Argument";
        case NVML_ERROR_NOT_FOUND: return "Not Found";
        case NVML_ERROR_INSUFFICIENT_SIZE: return "Insufficient Size";
        default: return "Unknown Error";
    }
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)hinstDLL;
    (void)fdwReason;
    (void)lpvReserved;
    return TRUE;
}
