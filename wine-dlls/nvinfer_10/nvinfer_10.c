#include <stdint.h>
#include <stddef.h>

#ifdef _WIN32
#define NV_EXPORT __declspec(dllexport)
#else
#define NV_EXPORT
#endif

/*
 * Safety stub for nvinfer_10.dll.
 * rc_super_resolution.dll is replaced natively on macOS, so TensorRT is not
 * needed at runtime. Exporting createInferRuntime_INTERNAL returning NULL
 * prevents any stray loader resolution failure.
 */
NV_EXPORT void * __cdecl createInferRuntime_INTERNAL(void *logger, int32_t version) {
    (void)logger;
    (void)version;
    return NULL;
}

NV_EXPORT void * __cdecl createInferBuilder_INTERNAL(void *logger, int32_t version) {
    (void)logger;
    (void)version;
    return NULL;
}

NV_EXPORT int32_t __cdecl getInferLibVersion(void) {
    return 100800; /* TensorRT 10.8.0 */
}

NV_EXPORT int32_t __cdecl getInferLibMajorVersion(void) { return 10; }
NV_EXPORT int32_t __cdecl getInferLibMinorVersion(void) { return 8; }
NV_EXPORT int32_t __cdecl getInferLibPatchVersion(void) { return 0; }
NV_EXPORT int32_t __cdecl getInferLibBuildVersion(void) { return 43; }
