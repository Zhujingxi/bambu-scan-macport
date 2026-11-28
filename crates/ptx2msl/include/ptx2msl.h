#ifndef PTX2MSL_H
#define PTX2MSL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PtxParamInfo {
    uint32_t offset;
    uint32_t size_bytes;
    uint32_t align_bytes;
    uint32_t is_pointer;
} PtxParamInfo;

typedef struct PtxKernelInfo {
    char         *name;
    char         *msl_name;
    uint32_t      param_total_bytes;
    uint32_t      param_count;
    PtxParamInfo *params;
    uint32_t      static_shared_bytes;
    uint32_t      spilled_shared_bytes;
    uint32_t      local_bytes;
    uint32_t      max_threads_per_block;
    uint32_t      uses_dyn_shared;
    uint32_t      uses_surfaces;
    uint32_t      uses_locks;
    uint32_t      compile_ok;
    char         *error_message;
} PtxKernelInfo;

typedef enum PtxSymbolSpace {
    PTX_SYM_GLOBAL = 0,
    PTX_SYM_CONST  = 1
} PtxSymbolSpace;

typedef struct PtxSymbolInfo {
    char     *name;
    uint64_t  offset;
    uint64_t  size_bytes;
    uint32_t  space;
    uint32_t  reserved;
} PtxSymbolInfo;

typedef struct PtxModuleResult {
    int32_t        ok;
    char          *msl_source;
    size_t         msl_source_len;
    char          *error_message;
    uint32_t       ptx_version_major;
    uint32_t       ptx_version_minor;
    uint32_t       sm_arch;
    uint32_t       reserved;
    uint64_t       module_data_bytes;
    uint8_t       *module_data_init;
    uint32_t       symbol_count;
    PtxSymbolInfo *symbols;
    uint32_t       kernel_count;
    PtxKernelInfo *kernels;
} PtxModuleResult;

/* Compile a NUL-terminated PTX 8.x source string into a complete MSL module. */
PtxModuleResult *ptx2msl_compile_module(const char *ptx_source);

/* msl_path is keyed by PTX content and translator version, or NULL to bypass caching. */
PtxModuleResult *ptx2msl_compile_module_cached(const char *ptx_source, const char *msl_path);

/* Free everything allocated by ptx2msl_compile_module. */
void ptx2msl_free_result(PtxModuleResult *result);

#ifdef __cplusplus
}
#endif

#endif /* PTX2MSL_H */
