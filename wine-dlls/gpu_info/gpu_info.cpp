#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

static float query_total_unified_mib(void) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        double mib = (double)ms.ullTotalPhys / (1024.0 * 1024.0);
        if (mib > 1024.0) {
            return (float)mib;
        }
    }
    return 24576.0f;
}

static float query_available_unified_mib(void) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        double total_mib = (double)ms.ullTotalPhys / (1024.0 * 1024.0);
        double avail_mib = (double)ms.ullAvailPhys / (1024.0 * 1024.0);
        /* Unified memory on Apple Silicon shares pagecache/GPU headroom cleanly. */
        double floor_mib = total_mib * 0.65;
        return (float)(avail_mib > floor_mib ? avail_mib : floor_mib);
    }
    return 16384.0f;
}

extern "C" {

void * __cdecl bs_gpu_info_move_assign(void *self, void *rhs) {
    (void)rhs;
    return self;
}

void * __cdecl bs_gpu_info_copy_assign(void *self, const void *rhs) {
    (void)rhs;
    return self;
}

float __cdecl bs_gpu_info_get_available_shared_gpu_memory(void) {
    return query_available_unified_mib();
}

float __cdecl bs_gpu_info_get_shared_gpu_memory(void) {
    return query_total_unified_mib();
}

uint8_t __cdecl bs_gpu_info_is_shared_gpu_memory_enough(const float *required_mib) {
    if (!required_mib) {
        return 1;
    }
    return query_available_unified_mib() >= *required_mib ? 1 : 0;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)hinstDLL;
    (void)fdwReason;
    (void)lpvReserved;
    return TRUE;
}

} /* extern "C" */
