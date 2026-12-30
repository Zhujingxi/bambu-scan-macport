#include <windows.h>
#include <GL/gl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_R32F
#define GL_R32F 0x822E
#endif

struct dim3 {
    unsigned int x, y, z;
    dim3(unsigned int vx = 1, unsigned int vy = 1, unsigned int vz = 1) : x(vx), y(vy), z(vz) {}
};

struct cudaChannelFormatDesc { int x, y, z, w, f; };
struct cudaResourceDesc {
    int resType;
    int pad;
    union {
        struct { void *array; } array;
        uint64_t raw[16];
    } res;
};

struct cudaDevicePropV2 {
    char     name[256];
    uint8_t  uuid[16];
    char     luid[8];
    uint32_t luidDeviceNodeMask;
    uint32_t pad0;
    size_t   totalGlobalMem;
    size_t   sharedMemPerBlock;
    int      regsPerBlock;
    int      warpSize;
    size_t   memPitch;
    int      maxThreadsPerBlock;
    int      maxThreadsDim[3];
    int      maxGridSize[3];
    int      clockRate;
    size_t   totalConstMem;
    int      major;
    int      minor;
    size_t   textureAlignment;
    size_t   texturePitchAlignment;
    int      deviceOverlap;
    int      multiProcessorCount;
    uint8_t  rest[792 - 0x188];
};

static_assert(sizeof(cudaDevicePropV2) == 792, "cudaDevicePropV2 size mismatch");
static_assert(offsetof(cudaDevicePropV2, multiProcessorCount) == 0x184, "multiProcessorCount offset mismatch");

extern "C" {
    void ** __stdcall __cudaRegisterFatBinary(void *fatCubin);
    void    __stdcall __cudaRegisterFatBinaryEnd(void **handle);
    void    __stdcall __cudaUnregisterFatBinary(void **handle);
    void    __stdcall __cudaRegisterFunction(void **handle, const char *hostFun, char *deviceFun,
                                             const char *deviceName, int thread_limit, void *tid,
                                             void *bid, dim3 *bDim, dim3 *gDim, int *wSize);
    void    __stdcall __cudaRegisterVar(void **handle, char *hostVar, char *deviceAddress,
                                        const char *deviceName, int ext, size_t size, int constant, int global);

    int     __stdcall cudaGetDeviceCount(int *count);
    int     __stdcall cudaGetDeviceProperties_v2(void *prop, int device);
    int     __stdcall cudaDeviceGetAttribute(int *val, int attr, int device);
    int     __stdcall cudaMemGetInfo(size_t *freeMem, size_t *totalMem);
    int     __stdcall cudaMalloc(void **devPtr, size_t size);
    int     __stdcall cudaFree(void *devPtr);
    int     __stdcall cudaHostRegister(void *ptr, size_t size, unsigned int flags);
    int     __stdcall cudaHostUnregister(void *ptr);
    int     __stdcall cudaDeviceReset(void);
    int     __stdcall cudaMemcpy(void *dst, const void *src, size_t count, int kind);
    int     __stdcall cudaMemcpyAsync(void *dst, const void *src, size_t count, int kind, void *stream);
    int     __stdcall cudaMemcpyToSymbol(const void *sym, const void *src, size_t count, size_t off, int kind);
    int     __stdcall cudaMemset(void *dst, int val, size_t count);
    int     __stdcall cudaMemsetAsync(void *dst, int val, size_t count, void *stream);
    int     __stdcall cudaLaunchKernel(const void *func, dim3 gridDim, dim3 blockDim, void **args, size_t sharedMem, void *stream);
    int     __stdcall cudaFuncGetAttributes(void *attr, const void *func);
    int     __stdcall cudaDeviceSynchronize(void);
    int     __stdcall cudaStreamCreate(void **pStream);
    int     __stdcall cudaStreamDestroy(void *stream);
    int     __stdcall cudaStreamSynchronize(void *stream);
    int     __stdcall cudaEventCreate(void **event);
    int     __stdcall cudaEventDestroy(void *event);
    int     __stdcall cudaEventRecord(void *event, void *stream);
    int     __stdcall cudaEventSynchronize(void *event);
    int     __stdcall cudaEventElapsedTime(float *ms, void *start, void *end);
    cudaChannelFormatDesc __stdcall cudaCreateChannelDesc(int x, int y, int z, int w, int f);
    int     __stdcall cudaGetChannelDesc(cudaChannelFormatDesc *desc, const void *array);
    int     __stdcall cudaMallocArray(void **array, const cudaChannelFormatDesc *desc, size_t w, size_t h, unsigned int flags);
    int     __stdcall cudaFreeArray(void *array);
    int     __stdcall cudaMemcpyToArray(void *dst, size_t wOff, size_t hOff, const void *src, size_t count, int kind);
    int     __stdcall cudaMemcpy2DToArray(void *dst, size_t wOff, size_t hOff, const void *src, size_t spitch, size_t width, size_t height, int kind);
    int     __stdcall cudaCreateSurfaceObject(uint64_t *pSurf, const cudaResourceDesc *desc);
    int     __stdcall cudaDestroySurfaceObject(uint64_t surf);
    int     __stdcall cudaGraphicsGLRegisterImage(void **resource, unsigned int image, unsigned int target, unsigned int flags);
    int     __stdcall cudaGraphicsUnregisterResource(void *resource);
    int     __stdcall cudaGraphicsMapResources(int count, void **resources, void *stream);
    int     __stdcall cudaGraphicsUnmapResources(int count, void **resources, void *stream);
    int     __stdcall cudaGraphicsSubResourceGetMappedArray(void **array, void *resource, unsigned int arrayIndex, unsigned int mipLevel);
    const char * __stdcall cudaGetErrorString(int err);
}

#define CHECK(expr) do { \
    int _e = (expr); \
    if (_e != 0) { \
        fprintf(stderr, "FAIL %s:%d: %s returned %d (%s)\n", __FILE__, __LINE__, #expr, _e, cudaGetErrorString(_e)); \
        return 1; \
    } \
} while (0)

struct FatBinBuilder {
    std::vector<uint8_t> blob;
    struct Wrapper {
        uint32_t magic;
        uint32_t version;
        const void *data;
        void *filename;
    } wrapper;

    void build(const char *ptx) {
        size_t plen = strlen(ptx) + 1;
        size_t padded = (plen + 7) & ~size_t(7);
        size_t entry_hdr = 88;
        size_t fat_hdr = 16;
        size_t fat_sz = entry_hdr + padded;
        blob.assign(fat_hdr + fat_sz, 0);

        uint8_t *fh = blob.data();
        *(uint32_t *)(fh + 0) = 0xba55ed50u;
        *(uint16_t *)(fh + 4) = 1;
        *(uint16_t *)(fh + 6) = (uint16_t)fat_hdr;
        *(uint64_t *)(fh + 8) = (uint64_t)fat_sz;

        uint8_t *eh = fh + fat_hdr;
        *(uint16_t *)(eh + 0) = 1; /* kind = PTX */
        *(uint16_t *)(eh + 2) = 0x0101;
        *(uint32_t *)(eh + 4) = (uint32_t)entry_hdr;
        *(uint64_t *)(eh + 8) = (uint64_t)padded;
        *(uint32_t *)(eh + 24) = 0x00080004u; /* PTX 8.4 */
        *(uint32_t *)(eh + 28) = 89u;         /* sm_89 */
        *(uint64_t *)(eh + 40) = 0x41ull;     /* uncompressed 64-bit */
        memcpy(eh + entry_hdr, ptx, plen);

        wrapper.magic = 0x466243b1u;
        wrapper.version = 1;
        wrapper.data = blob.data();
        wrapper.filename = nullptr;
    }
};

struct UvaPacket {
    float  *in_a;
    double *in_b;
    double *out_c;
    int32_t n;
    int32_t pad;
};

static const char *TEST_PTX = R"(
.version 8.4
.target sm_89
.address_size 64

.global .align 4 .u32 g_lut[4] = {11, 22, 33, 44};
.global .align 8 .u64 g_dyn_ptr = 0;

.visible .entry k_uva_fp64(
    .param .u64 p_pkt
)
{
    .reg .pred %p<4>;
    .reg .u32 %r<8>;
    .reg .u64 %rd<16>;
    .reg .f32 %f<4>;
    .reg .f64 %fd<12>;

    ld.param.u64 %rd1, [p_pkt];
    mov.u32 %r1, %tid.x;
    ld.global.s32 %r2, [%rd1+24];
    setp.ge.s32 %p1, %r1, %r2;
    @%p1 bra DONE;

    ld.global.u64 %rd2, [%rd1+0];
    ld.global.u64 %rd3, [%rd1+8];
    ld.global.u64 %rd4, [%rd1+16];
    cvt.s64.s32 %rd5, %r1;
    shl.b64 %rd6, %rd5, 2;
    add.u64 %rd7, %rd2, %rd6;
    shl.b64 %rd8, %rd5, 3;
    add.u64 %rd9, %rd3, %rd8;
    add.u64 %rd10, %rd4, %rd8;

    ld.global.f32 %f1, [%rd7];
    ld.global.f64 %fd1, [%rd9];
    cvt.f64.f32 %fd2, %f1;
    mul.rn.f64 %fd3, %fd2, %fd2;
    fma.rn.f64 %fd4, %fd1, %fd1, %fd3;
    sqrt.rn.f64 %fd5, %fd4;
    mov.f64 %fd6, 0d3FF2000000000000;
    mov.f64 %fd7, 0d4008000000000000;
    div.rn.f64 %fd8, %fd1, %fd7;
    mul.rn.f64 %fd9, %fd5, %fd6;
    sub.f64 %fd10, %fd9, %fd8;
    st.global.f64 [%rd10], %fd10;
DONE:
    ret;
}

.visible .entry k_smem_matmul(
    .param .u64 p_A,
    .param .u64 p_B,
    .param .u64 p_C,
    .param .u32 p_N
)
{
    .shared .align 16 .b8 smemA[1024];
    .shared .align 16 .b8 smemB[1024];
    .reg .pred %p<2>;
    .reg .u32 %r<16>;
    .reg .u64 %rd<16>;
    .reg .f32 %f<8>;

    ld.param.u64 %rd1, [p_A];
    ld.param.u64 %rd2, [p_B];
    ld.param.u64 %rd3, [p_C];
    ld.param.u32 %r1, [p_N];

    mov.u32 %r2, %tid.x;
    mov.u32 %r3, %tid.y;
    mad.lo.u32 %r4, %r3, %r1, %r2;
    cvt.u64.u32 %rd4, %r4;
    shl.b64 %rd5, %rd4, 2;
    add.u64 %rd6, %rd1, %rd5;
    add.u64 %rd7, %rd2, %rd5;
    ld.global.f32 %f1, [%rd6];
    ld.global.f32 %f2, [%rd7];

    mov.u32 %r5, smemA;
    mov.u32 %r6, smemB;
    shl.b32 %r7, %r4, 2;
    add.u32 %r8, %r5, %r7;
    add.u32 %r9, %r6, %r7;
    st.shared.f32 [%r8], %f1;
    st.shared.f32 [%r9], %f2;
    bar.sync 0;

    mov.f32 %f3, 0f00000000;
    mov.u32 %r10, 0;
LOOP_K:
    setp.ge.u32 %p1, %r10, %r1;
    @%p1 bra END_K;
    mad.lo.u32 %r11, %r3, %r1, %r10;
    shl.b32 %r11, %r11, 2;
    add.u32 %r12, %r5, %r11;
    ld.shared.f32 %f4, [%r12];
    mad.lo.u32 %r13, %r10, %r1, %r2;
    shl.b32 %r13, %r13, 2;
    add.u32 %r14, %r6, %r13;
    ld.shared.f32 %f5, [%r14];
    fma.rn.f32 %f3, %f4, %f5, %f3;
    add.u32 %r10, %r10, 1;
    bra LOOP_K;
END_K:
    add.u64 %rd8, %rd3, %rd5;
    st.global.f32 [%rd8], %f3;
    ret;
}

.visible .entry k_warp_atom_bits(
    .param .u64 p_out_shfl,
    .param .u64 p_out_ballot,
    .param .u64 p_out_bits,
    .param .u64 p_atom_u64,
    .param .u64 p_atom_f32
)
{
    .reg .pred %p<4>;
    .reg .u32 %r<16>;
    .reg .u64 %rd<16>;
    .reg .f32 %f<4>;

    ld.param.u64 %rd1, [p_out_shfl];
    ld.param.u64 %rd2, [p_out_ballot];
    ld.param.u64 %rd3, [p_out_bits];
    ld.param.u64 %rd4, [p_atom_u64];
    ld.param.u64 %rd5, [p_atom_f32];

    mov.u32 %r1, %tid.x;
    add.u32 %r2, %r1, 1;
    shfl.sync.bfly.b32 %r3|%p1, %r2, 16, 31, -1;
    add.u32 %r2, %r2, %r3;
    shfl.sync.bfly.b32 %r3|%p1, %r2, 8, 31, -1;
    add.u32 %r2, %r2, %r3;
    shfl.sync.bfly.b32 %r3|%p1, %r2, 4, 31, -1;
    add.u32 %r2, %r2, %r3;
    shfl.sync.bfly.b32 %r3|%p1, %r2, 2, 31, -1;
    add.u32 %r2, %r2, %r3;
    shfl.sync.bfly.b32 %r3|%p1, %r2, 1, 31, -1;
    add.u32 %r2, %r2, %r3;
    selp.u32 %r4, %r2, 0, %p1;

    cvt.u64.u32 %rd6, %r1;
    shl.b64 %rd7, %rd6, 2;
    add.u64 %rd8, %rd1, %rd7;
    st.global.u32 [%rd8], %r4;

    and.b32 %r5, %r1, 1;
    setp.eq.u32 %p2, %r5, 0;
    vote.sync.ballot.b32 %r6, %p2, -1;
    add.u64 %rd9, %rd2, %rd7;
    st.global.u32 [%rd9], %r6;

    // Test lop3.b32 (0xCA: (a & b) | (~a & c)), prmt.b32, bfe, bfi, popc
    mov.u32 %r7, 0x11223344;
    mov.u32 %r8, 0xAABBCCDD;
    mov.u32 %r9, 0xF0F00F0F;
    lop3.b32 %r10, %r9, %r7, %r8, 0xCA;
    prmt.b32 %r11, %r7, %r8, 0x7250;
    setp.eq.u32 %p3, %r1, 0;
    @%p3 st.global.u32 [%rd3+0], %r10;
    @%p3 st.global.u32 [%rd3+4], %r11;

    cvt.u64.u32 %rd10, %r2;
    @%p3 atom.global.add.u64 %rd11, [%rd4], 1000;
    red.global.add.u64 [%rd4+8], 1;
    mov.f32 %f1, 0f3FC00000;
    red.global.add.f32 [%rd5], %f1;
    ret;
}

.visible .entry k_globals_inc(
    .param .u64 p_out,
    .param .u32 p_val
)
{
    .reg .pred %p<4>;
    .reg .u32 %r<6>;
    .reg .u64 %rd<6>;

    ld.param.u64 %rd1, [p_out];
    ld.param.u32 %r1, [p_val];
    mov.u32 %r2, %tid.x;
    setp.lt.u32 %p1, %r2, 4;
    @!%p1 bra SKIP_LUT;
    mov.u64 %rd2, g_lut;
    cvt.u64.u32 %rd3, %r2;
    shl.b64 %rd3, %rd3, 2;
    add.u64 %rd2, %rd2, %rd3;
    ld.global.u32 %r3, [%rd2];
    add.u32 %r3, %r3, %r1;
    add.u64 %rd1, %rd1, %rd3;
    st.global.u32 [%rd1], %r3;
SKIP_LUT:
    setp.eq.u32 %p2, %r2, 0;
    @!%p2 bra DONE_G;
    mov.u64 %rd4, g_dyn_ptr;
    ld.global.u64 %rd5, [%rd4];
    atom.global.add.u32 %r4, [%rd5], 1;
DONE_G:
    ret;
}

.visible .entry k_surface_rw(
    .param .u64 p_surf,
    .param .u64 p_out
)
{
    .reg .u32 %r<6>;
    .reg .u64 %rd<4>;
    ld.param.u64 %rd1, [p_surf];
    ld.param.u64 %rd2, [p_out];
    mov.u32 %r1, %tid.x;
    mov.u32 %r2, %tid.y;
    mul.lo.u32 %r3, %r1, 4;
    add.u32 %r4, %r2, %r1;
    add.u32 %r4, %r4, 100;
    sust.b.2d.b32.trap [%rd1, {%r3, %r2}], %r4;
    bar.sync 0;
    suld.b.2d.b32.trap %r5, [%rd1, {%r3, %r2}];
    mad.lo.u32 %r3, %r2, 4, %r1;
    cvt.u64.u32 %rd3, %r3;
    shl.b64 %rd3, %rd3, 2;
    add.u64 %rd2, %rd2, %rd3;
    st.global.u32 [%rd2], %r5;
    ret;
}

.visible .entry k_surface_read(
    .param .u64 p_surf,
    .param .u64 p_out,
    .param .u32 p_w
)
{
    .reg .u32 %r<8>;
    .reg .u64 %rd<4>;
    ld.param.u64 %rd1, [p_surf];
    ld.param.u64 %rd2, [p_out];
    ld.param.u32 %r6, [p_w];
    mov.u32 %r1, %tid.x;
    mov.u32 %r2, %tid.y;
    mul.lo.u32 %r3, %r1, 4;
    suld.b.2d.b32.trap %r5, [%rd1, {%r3, %r2}];
    mad.lo.u32 %r7, %r2, %r6, %r1;
    cvt.u64.u32 %rd3, %r7;
    shl.b64 %rd3, %rd3, 2;
    add.u64 %rd2, %rd2, %rd3;
    st.global.u32 [%rd2], %r5;
    ret;
}

.visible .entry k_spill_40k(
    .param .u64 p_in,
    .param .u64 p_out
)
{
    .shared .align 16 .b8 sbuf[40960];
    .reg .u32 %r<8>;
    .reg .u64 %rd<6>;

    ld.param.u64 %rd1, [p_in];
    ld.param.u64 %rd2, [p_out];
    mov.u32 %r1, %tid.x;
    mov.u32 %r2, %ctaid.x;
    mad.lo.u32 %r3, %r2, 64, %r1;
    cvt.u64.u32 %rd3, %r3;
    shl.b64 %rd4, %rd3, 2;
    add.u64 %rd1, %rd1, %rd4;
    ld.global.u32 %r4, [%rd1];

    mov.u32 %r5, sbuf;
    add.u32 %r6, %r5, 36864;
    shl.b32 %r7, %r1, 2;
    add.u32 %r6, %r6, %r7;
    st.shared.u32 [%r6], %r4;
    bar.sync 0;

    xor.b32 %r7, %r1, 63;
    shl.b32 %r7, %r7, 2;
    add.u32 %r6, %r5, 36864;
    add.u32 %r6, %r6, %r7;
    ld.shared.u32 %r4, [%r6];
    add.u32 %r4, %r4, %r2;

    add.u64 %rd2, %rd2, %rd4;
    st.global.u32 [%rd2], %r4;
    ret;
}

.func (.param .b32 f_ret) f_read_gen_u32(.param .u64 p_ptr)
{
    .reg .b32 %r<2>;
    .reg .b64 %rd<2>;
    ld.param.u64 %rd0, [p_ptr];
    ld.u32 %r0, [%rd0+0];
    add.u32 %r1, %r0, 5;
    st.param.b32 [f_ret], %r1;
    ret;
}

.func (.param .b32 f_accum_local) f_accum(.param .u32 p_base)
{
    .local .align 4 .b8 larr[16];
    .reg .b32 %r<6>;
    .reg .b64 %rd<4>;
    ld.param.u32 %r0, [p_base];
    add.u32 %r1, %r0, 10;
    st.local.u32 [larr+8], %r1;
    mov.u64 %rd0, larr;
    add.u64 %rd1, %rd0, 8;
    cvta.to.local.u64 %rd2, %rd1;
    {
        .param .b64 p0;
        .param .b32 r0;
        st.param.u64 [p0], %rd2;
        call.uni (r0), f_read_gen_u32, (p0);
        ld.param.b32 %r2, [r0];
    }
    ld.local.u32 %r3, [larr+8];
    add.u32 %r4, %r2, %r3;
    st.param.b32 [f_accum_local], %r4;
    ret;
}

.visible .entry k_func_local_test(
    .param .u64 p_out
)
{
    .local .align 4 .b8 caller_lmem[8];
    .reg .b32 %r<6>;
    .reg .b64 %rd<4>;
    ld.param.u64 %rd0, [p_out];
    mov.u32 %r0, %tid.x;
    st.local.u32 [caller_lmem+4], %r0;
    {
        .param .b32 p0;
        .param .b32 r0;
        st.param.b32 [p0], %r0;
        call.uni (r0), f_accum, (p0);
        ld.param.b32 %r1, [r0];
    }
    ld.local.u32 %r2, [caller_lmem+4];
    add.u32 %r3, %r1, %r2;
    cvt.u64.u32 %rd1, %r3;
    cvt.u64.u32 %rd2, %r0;
    shl.b64 %rd2, %rd2, 2;
    add.u64 %rd3, %rd0, %rd2;
    st.global.u32 [%rd3], %r3;
    ret;
}

// --lock-stress: one threadgroup spins `iters` dependent xorshift rounds (iters ~ GPU time), then thread 0 writes
// out[1] = state and out[0] = 0xC0FFEE01 (sentinel). iters=1 is the "mini kernel".
.visible .entry k_lock_spin(
    .param .u64 p_out,
    .param .u32 p_iters
)
{
    .reg .pred %p<3>;
    .reg .u32 %r<8>;
    .reg .u64 %rd<2>;

    ld.param.u64 %rd1, [p_out];
    ld.param.u32 %r1, [p_iters];
    mov.u32 %r2, %tid.x;
    add.u32 %r3, %r2, 0x9E3779B9;
    mov.u32 %r4, 0;
SPIN:
    setp.ge.u32 %p1, %r4, %r1;
    @%p1 bra SPIN_END;
    shl.b32 %r5, %r3, 13;
    xor.b32 %r3, %r3, %r5;
    shr.u32 %r5, %r3, 17;
    xor.b32 %r3, %r3, %r5;
    shl.b32 %r5, %r3, 5;
    xor.b32 %r3, %r3, %r5;
    add.u32 %r4, %r4, 1;
    bra SPIN;
SPIN_END:
    setp.ne.u32 %p2, %r2, 0;
    @%p2 bra SPIN_DONE;
    st.global.u32 [%rd1+4], %r3;
    mov.u32 %r6, 0xC0FFEE01;
    st.global.u32 [%rd1], %r6;
SPIN_DONE:
    ret;
}
)";

static void stub_uva_fp64() {}
static void stub_smem_matmul() {}
static void stub_warp_atom_bits() {}
static void stub_globals_inc() {}
static void stub_surface_rw() {}
static void stub_surface_read() {}
static void stub_spill_40k() {}
static void stub_func_local_test() {}
static void stub_lock_spin() {}

// ---------------------------------------------------------------------------------------------------------------
// --lock-stress: reproduces the g_lock / IPC bottleneck of the cudart replacement without a scanner.
//   cudart_test.exe --lock-stress [--spin-ms=400] [--reps=20] [--expect-max-ms=N] [--expect-max-spins=X]
// Must be argv[1] (no other mode flag, so not combinable with --precompiled) and needs a normal run:
// BAMBUSCAN_REQUIRE_PRECOMPILED must be unset (the spin kernel is JIT-compiled). Via the wrapper:
//   tests/cudart_harness/run_wine_test.sh --lock-stress --expect-max-spins=2.5
// Output is one machine-readable line per test:
//   LOCKSTRESS T1 n=.. p50=..ms p95=..ms max=..ms over50=.. [s_rep_ms=.. reps=..]
// s_rep_ms is the mean duration of one S round (spin kernel + sync, including contention), i.e. roughly one spin.
// Pass/fail criteria (optional, both may be combined; default is measurement only):
//   --expect-max-ms=N      max latency must be < N ms (absolute)
//   --expect-max-spins=X   max latency must be < X * s_rep_ms (relative to the measured spin, more robust)
// Expectation: with the fair g_lock, T1 max is about 1x spin and T2 max up to about 2x spin (the GPU queue
// serializes the R kernel behind S's spin). Without it (FIRSTFIT) the max reaches 3-10x spin. X=2.5 separates the two.
//   T1  S: reps x (spin kernel on s1 + cudaDeviceSynchronize)   M: cudaMemGetInfo @ ~100 Hz -> M latency
//   T2  S: reps x (spin kernel on s1 + cudaStreamSynchronize(s1))
//       R: mini kernel on s2 + cudaStreamSynchronize(s2) @ ~60 Hz -> R latency (M runs too, reported as T2M)
// ---------------------------------------------------------------------------------------------------------------
static LARGE_INTEGER g_ls_qpf;
static double ls_ms_since(const LARGE_INTEGER &t0) {
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)g_ls_qpf.QuadPart;
}

struct StressCtx {
    void *s1 = nullptr, *s2 = nullptr;
    uint32_t *out_s = nullptr, *out_r = nullptr;
    uint32_t iters = 0;
    int reps = 20;
    bool stream_sync = false;          // S uses cudaStreamSynchronize(s1) instead of cudaDeviceSynchronize
    std::atomic<bool> s_done{false};
    std::atomic<bool> failed{false};
    std::vector<double> m_lat, r_lat;  // ms
    double s_total_ms = 0;
};

static int stress_launch_spin(uint32_t *out, uint32_t iters, void *stream) {
    void *args[] = { &out, &iters };
    return cudaLaunchKernel((const void *)&stub_lock_spin, dim3(1), dim3(32), args, 0, stream);
}

static bool stress_check_sentinel(uint32_t *out, const char *who) {
    if (out[0] != 0xC0FFEE01u) {
        fprintf(stderr, "lock-stress: %s sentinel missing (got 0x%08x)\n", who, out[0]);
        return false;
    }
    out[0] = 0;
    return true;
}

static DWORD WINAPI stress_s_thread(LPVOID p) {
    StressCtx *c = (StressCtx *)p;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    for (int i = 0; i < c->reps && !c->failed; ++i) {
        int e = stress_launch_spin(c->out_s, c->iters, c->s1);
        if (e == 0) e = c->stream_sync ? cudaStreamSynchronize(c->s1) : cudaDeviceSynchronize();
        if (e != 0 || !stress_check_sentinel(c->out_s, "S")) {
            fprintf(stderr, "lock-stress: S failed (%d)\n", e);
            c->failed = true;
        }
    }
    c->s_total_ms = ls_ms_since(t0);
    c->s_done = true;
    return 0;
}

static DWORD WINAPI stress_m_thread(LPVOID p) {
    StressCtx *c = (StressCtx *)p;
    while (!c->s_done) {
        size_t f = 0, t = 0;
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        int e = cudaMemGetInfo(&f, &t);
        double ms = ls_ms_since(t0);
        if (e != 0) {
            c->failed = true;
            break;
        }
        c->m_lat.push_back(ms);
        Sleep(10);
    }
    return 0;
}

static DWORD WINAPI stress_r_thread(LPVOID p) {
    StressCtx *c = (StressCtx *)p;
    while (!c->s_done) {
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        int e = stress_launch_spin(c->out_r, 1, c->s2);
        if (e == 0) e = cudaStreamSynchronize(c->s2);
        double ms = ls_ms_since(t0);
        if (e != 0 || !stress_check_sentinel(c->out_r, "R")) {
            c->failed = true;
            break;
        }
        c->r_lat.push_back(ms);
        Sleep(16);
    }
    return 0;
}

static bool stress_report(const char *name, std::vector<double> v, const StressCtx &c, double expect_max_ms, double expect_max_spins) {
    if (v.empty()) { printf("LOCKSTRESS %s n=0 (no samples)\n", name); return false; }
    std::sort(v.begin(), v.end());
    auto pct = [&](double q) { return v[std::min(v.size() - 1, (size_t)(q * (double)v.size()))]; };
    size_t over = 0;
    for (double x : v) over += x > 50.0;
    printf("LOCKSTRESS %s n=%zu p50=%.1fms p95=%.1fms max=%.1fms over50=%zu s_rep_ms=%.1f reps=%d\n", name, v.size(),
           pct(0.50), pct(0.95), v.back(), over, c.s_total_ms / c.reps, c.reps);
    bool ok = expect_max_ms <= 0 || v.back() < expect_max_ms;
    if (expect_max_spins > 0 && v.back() >= expect_max_spins * (c.s_total_ms / c.reps)) ok = false;
    return ok;
}

static int run_lock_stress(int argc, char **argv) {
    double spin_target_ms = 400.0, expect_max_ms = 0.0, expect_max_spins = 0.0;
    int reps = 20;
    for (int i = 2; i < argc; ++i) {
        if (!strncmp(argv[i], "--spin-ms=", 10)) spin_target_ms = atof(argv[i] + 10);
        else if (!strncmp(argv[i], "--reps=", 7)) reps = atoi(argv[i] + 7);
        else if (!strncmp(argv[i], "--expect-max-ms=", 16)) expect_max_ms = atof(argv[i] + 16);
        else if (!strncmp(argv[i], "--expect-max-spins=", 19)) expect_max_spins = atof(argv[i] + 19);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    QueryPerformanceFrequency(&g_ls_qpf);
    setbuf(stdout, nullptr);
    printf("=== BambuScan cudart lock stress (reps=%d, spin target %.0f ms%s) ===\n", reps, spin_target_ms,
           expect_max_ms > 0 || expect_max_spins > 0 ? ", max-latency criterion ON" : ", measurement only");

    std::string ptx = std::string("// cold-salt-") +
        std::to_string((long long)std::chrono::steady_clock::now().time_since_epoch().count()) + "\n" + TEST_PTX;
    FatBinBuilder fb;
    fb.build(ptx.c_str());
    void **h = __cudaRegisterFatBinary(&fb.wrapper);
    __cudaRegisterFatBinaryEnd(h);
    if (!h || !*h) { fprintf(stderr, "Fatbin registration failed!\n"); return 1; }
    __cudaRegisterFunction(h, (const char *)&stub_lock_spin, (char *)"k_lock_spin", "k_lock_spin", -1, 0, 0, 0, 0, 0);

    StressCtx c;
    CHECK(cudaStreamCreate(&c.s1));
    CHECK(cudaStreamCreate(&c.s2));
    CHECK(cudaMalloc((void **)&c.out_s, 64));
    CHECK(cudaMalloc((void **)&c.out_r, 64));
    c.out_s[0] = c.out_r[0] = 0;

    // Calibrate iters so one spin kernel + sync takes ~spin_target_ms of GPU time (loop is linear in iters).
    uint32_t iters = 1u << 20;
    double ms = 0;
    for (int round = 0; round < 8; ++round) {
        LARGE_INTEGER t0;
        CHECK(cudaDeviceSynchronize());
        QueryPerformanceCounter(&t0);
        CHECK(stress_launch_spin(c.out_s, iters, c.s1));
        CHECK(cudaDeviceSynchronize());
        ms = ls_ms_since(t0);
        if (!stress_check_sentinel(c.out_s, "calibration")) return 1;
        if (ms >= 100.0) break;
        iters = (uint32_t)std::min<double>(4e9, (double)iters * std::min(16.0, std::max(2.0, 150.0 / std::max(ms, 1.0))));
    }
    iters = (uint32_t)std::min<double>(4e9, (double)iters * spin_target_ms / std::max(ms, 1.0));
    {
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        CHECK(stress_launch_spin(c.out_s, iters, c.s1));
        CHECK(cudaDeviceSynchronize());
        ms = ls_ms_since(t0);
        if (!stress_check_sentinel(c.out_s, "calibration")) return 1;
    }
    c.iters = iters;
    c.reps = reps;
    printf("calibration: iters=%u -> spin kernel + sync = %.1f ms\n", iters, ms);

    bool ok = true;
    for (int test = 1; test <= 2; ++test) {
        c.s_done = false;
        c.failed = false;
        c.m_lat.clear();
        c.r_lat.clear();
        c.stream_sync = test == 2;
        const LPTHREAD_START_ROUTINE workers[] = {stress_s_thread, stress_m_thread, stress_r_thread};
        HANDLE threads[3];
        int started = 0;
        const int count = test == 1 ? 2 : 3;
        for (; started < count; ++started) {
            if (started == 1) Sleep(20);  // let S enter its first sync
            threads[started] = CreateThread(nullptr, 0, workers[started], &c, 0, nullptr);
            if (!threads[started]) {
                fprintf(stderr, "lock-stress: CreateThread failed (%lu)\n", GetLastError());
                c.failed = true;
                break;
            }
        }
        for (int i = 0; i < started; ++i) {
            if (WaitForSingleObject(threads[i], INFINITE) != WAIT_OBJECT_0) {
                fprintf(stderr, "lock-stress: thread wait failed (%lu)\n", GetLastError());
                ExitProcess(1);  // Workers may still be using the stack-owned context.
            }
            CloseHandle(threads[i]);
        }
        if (c.failed) { fprintf(stderr, "lock-stress: T%d failed\n", test); return 1; }
        if (test == 1) {
            ok &= stress_report("T1", c.m_lat, c, expect_max_ms, expect_max_spins);
        } else {
            ok &= stress_report("T2", c.r_lat, c, expect_max_ms, expect_max_spins);
            stress_report("T2M", c.m_lat, c, 0, 0);
        }
    }
    CHECK(cudaFree(c.out_s));
    CHECK(cudaFree(c.out_r));
    CHECK(cudaStreamDestroy(c.s1));
    CHECK(cudaStreamDestroy(c.s2));
    __cudaUnregisterFatBinary(h);
    if (!ok) {
        printf("LOCKSTRESS FAIL: max latency over limit (");
        if (expect_max_ms > 0) printf("expect-max-ms=%.1f", expect_max_ms);
        if (expect_max_ms > 0 && expect_max_spins > 0) printf(", ");
        if (expect_max_spins > 0) printf("expect-max-spins=%.2f", expect_max_spins);
        printf(")\n");
        return 1;
    }
    printf("LOCKSTRESS DONE\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--lock-stress") == 0) return run_lock_stress(argc, argv);
    if (argc == 2 && strcmp(argv[1], "--dump-ptx") == 0) {
        fputs(TEST_PTX, stdout);
        return 0;
    }
    const bool precompiled = argc == 2 && strcmp(argv[1], "--precompiled") == 0;
    setbuf(stdout, nullptr);
    printf("=== BambuScan Wine cudart64_12 End-to-End Harness ===\n");
    int count = 0;
    CHECK(cudaGetDeviceCount(&count));
    printf("1. Device count: %d\n", count);
    if (count < 1) return 1;

    cudaDevicePropV2 prop{};
    CHECK(cudaGetDeviceProperties_v2(&prop, 0));
    int warp_sz = 0, smem_attr = 0, mp = 0;
    CHECK(cudaDeviceGetAttribute(&warp_sz, 10, 0));
    CHECK(cudaDeviceGetAttribute(&smem_attr, 8, 0));
    CHECK(cudaDeviceGetAttribute(&mp, 16, 0));
    size_t fmem = 0, tmem = 0;
    CHECK(cudaMemGetInfo(&fmem, &tmem));
    printf("   GPU: %s, cores=%d (prop=%d), totalMem=%.2f GB, sharedMem=%zu (%d), warp=%d\n",
           prop.name, mp, prop.multiProcessorCount,
           (double)prop.totalGlobalMem / (1024.0 * 1024.0 * 1024.0),
           prop.sharedMemPerBlock, smem_attr, warp_sz);
    if (mp <= 0 || mp != prop.multiProcessorCount) {
        fprintf(stderr, "MP count verification failed: attr=%d prop=%d\n", mp, prop.multiProcessorCount);
        return 1;
    }

    // A synchronous fill must observe a preceding queued fill on the same stream.
    {
        uint8_t *bytes = nullptr;
        CHECK(cudaMalloc((void **)&bytes, 4096));
        CHECK(cudaMemset(bytes, 0x1ab, 4096));
        if (bytes[0] != 0xab || bytes[4095] != 0xab) return 1;
        CHECK(cudaMemsetAsync(bytes, 0x12, 4096, nullptr));
        CHECK(cudaMemset(bytes + 4, 0x34, 4088));
        CHECK(cudaMemset(bytes + 7, 0x56, 1));
        if (bytes[0] != 0x12 || bytes[4] != 0x34 || bytes[7] != 0x56 ||
            bytes[4091] != 0x34 || bytes[4095] != 0x12) return 1;
        CHECK(cudaFree(bytes));
    }

    const size_t dedicated_bytes = 16 * 1024 * 1024;
    for (int cycle = 0; cycle < 4; ++cycle) {
        void *first = nullptr, *second = nullptr;
        CHECK(cudaMalloc(&first, dedicated_bytes));
        CHECK(cudaMalloc(&second, dedicated_bytes));
        CHECK(cudaFree(first));
        CHECK(cudaMalloc(&first, dedicated_bytes));
        CHECK(cudaFree(second));
        CHECK(cudaFree(first));
        size_t available = 0;
        CHECK(cudaMemGetInfo(&available, &tmem));
        if (available + dedicated_bytes / 2 < fmem) {
            fprintf(stderr, "Dedicated buffers retained %zu bytes after cycle %d\n", fmem - available, cycle);
            return 1;
        }
    }

    // Empty arena slabs (<= 2 MiB suballocations) should reclaim back to at most 1 warm 4 MiB arena slab.
    {
        const size_t small_bytes = 1536 * 1024; // 1.5 MiB -> 2 per 4 MiB arena slab
        std::vector<void *> ptrs(16, nullptr);  // 8 arena slabs = 32 MiB
        for (size_t i = 0; i < ptrs.size(); ++i) CHECK(cudaMalloc(&ptrs[i], small_bytes));
        for (size_t i = 0; i < ptrs.size(); ++i) CHECK(cudaFree(ptrs[i]));
        size_t available = 0;
        CHECK(cudaMemGetInfo(&available, &tmem));
        if (available + 8 * 1024 * 1024 < fmem) {
            fprintf(stderr, "Empty arena slabs retained %zu bytes\n", fmem - available);
            return 1;
        }
    }

    // Duplicate cudaHostRegister must reject without leaking a second GPU shadow buffer.
    {
        const size_t host_bytes = 8 * 1024 * 1024;
        std::vector<uint8_t> host_buf(host_bytes, 0x5Au);
        size_t before = 0, after = 0;
        CHECK(cudaMemGetInfo(&before, &tmem));
        CHECK(cudaHostRegister(host_buf.data(), host_bytes, 0));
        int dup_err = cudaHostRegister(host_buf.data(), host_bytes, 0);
        if (dup_err != 712) {
            fprintf(stderr, "Expected duplicate cudaHostRegister error 712, got %d\n", dup_err);
            return 1;
        }
        CHECK(cudaHostUnregister(host_buf.data()));
        CHECK(cudaMemGetInfo(&after, &tmem));
        if (after + host_bytes / 2 < before) {
            fprintf(stderr, "cudaHostRegister shadow buffer retained %zu bytes\n", before - after);
            return 1;
        }
    }

    // Cold fatbin compile timing
    FatBinBuilder fb;
    std::string cold_ptx = precompiled ? TEST_PTX : std::string("// cold-salt-") +
        std::to_string((long long)std::chrono::steady_clock::now().time_since_epoch().count()) + "\n" + TEST_PTX;
    fb.build(cold_ptx.c_str());

    if (precompiled) {
        FatBinBuilder missing;
        std::string unprepared_ptx = cold_ptx + "\n// unprepared";
        missing.build(unprepared_ptx.c_str());
        void **unexpected = __cudaRegisterFatBinary(&missing.wrapper);
        bool registered = unexpected && *unexpected;
        __cudaUnregisterFatBinary(unexpected);
        if (registered) {
            fprintf(stderr, "Unprepared PTX registered in precompiled-only mode\n");
            return 1;
        }
    }

    auto tc0 = std::chrono::steady_clock::now();
    void **h = __cudaRegisterFatBinary(&fb.wrapper);
    __cudaRegisterFatBinaryEnd(h);
    double cold_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc0).count();
    if (!h || !*h) { fprintf(stderr, "Fatbin registration failed!\n"); return 1; }
    __cudaRegisterFunction(h, (const char *)&stub_uva_fp64, (char *)"k_uva_fp64", "k_uva_fp64", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_smem_matmul, (char *)"k_smem_matmul", "k_smem_matmul", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_warp_atom_bits, (char *)"k_warp_atom_bits", "k_warp_atom_bits", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_globals_inc, (char *)"k_globals_inc", "k_globals_inc", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_surface_rw, (char *)"k_surface_rw", "k_surface_rw", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_surface_read, (char *)"k_surface_read", "k_surface_read", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_spill_40k, (char *)"k_spill_40k", "k_spill_40k", -1, 0, 0, 0, 0, 0);
    __cudaRegisterFunction(h, (const char *)&stub_func_local_test, (char *)"k_func_local_test", "k_func_local_test", -1, 0, 0, 0, 0, 0);

    static int dummy_lut = 0;
    static void *dummy_dyn = nullptr;
    __cudaRegisterVar(h, (char *)&dummy_lut, (char *)"g_lut", "g_lut", 0, 16, 0, 1);
    __cudaRegisterVar(h, (char *)&dummy_dyn, (char *)"g_dyn_ptr", "g_dyn_ptr", 0, 8, 0, 1);

    // Warm fatbin reload timing (identical PTX hits MTLBinaryArchive)
    FatBinBuilder fb_warm;
    fb_warm.build(cold_ptx.c_str());
    auto tw0 = std::chrono::steady_clock::now();
    void **h2 = __cudaRegisterFatBinary(&fb_warm.wrapper);
    __cudaRegisterFatBinaryEnd(h2);
    double warm_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw0).count();
    if (!h2 || !*h2 || *h == *h2) {
        fprintf(stderr, "Repeated fatbin registration failed\n");
        return 1;
    }
    __cudaUnregisterFatBinary(h2);
    printf("2. Fatbin %s: first=%.2f ms, repeat=%.2f ms\n",
           precompiled ? "precompiled registration" : "compile", cold_ms, warm_ms);

    // Test 3: Unified Memory + UVA interior struct pointers + .f32/.f64 Soft-FP64 (< 1e-12)
    const int N64 = 64;
    UvaPacket *pkt = nullptr;
    float *in_a = nullptr;
    double *in_b = nullptr, *out_c = nullptr;
    CHECK(cudaMalloc((void **)&pkt, sizeof(UvaPacket)));
    CHECK(cudaMalloc((void **)&in_a, N64 * sizeof(float)));
    CHECK(cudaMalloc((void **)&in_b, N64 * sizeof(double)));
    CHECK(cudaMalloc((void **)&out_c, N64 * sizeof(double)));

    for (int i = 0; i < N64; ++i) {
        in_a[i] = (float)(1.25 * (i + 1));
        in_b[i] = 0.375 * (i + 3) + 1e-9 * i;
    }
    pkt->in_a = in_a;
    pkt->in_b = in_b;
    pkt->out_c = out_c;
    pkt->n = N64;

    void *args1[] = { &pkt };
    CHECK(cudaLaunchKernel((const void *)&stub_uva_fp64, dim3(1), dim3(64), args1, 0, nullptr));
    CHECK(cudaDeviceSynchronize());

    double max_err = 0.0;
    int shown = 0;
    for (int i = 0; i < N64; ++i) {
        double da = (double)in_a[i];
        double db = in_b[i];
        double ref = sqrt(da * da + db * db) * 1.125 - db / 3.0;
        double err = fabs(out_c[i] - ref);
        if (err > 1e-12 && shown < 4) {
            printf("   [fp64 mismatch %d] in_a=%.4f in_b=%.6f out=%.12f ref=%.12f\n",
                   i, in_a[i], db, out_c[i], ref);
            shown++;
        }
        if (err > max_err) max_err = err;
    }
    printf("3. UVA interior struct + Soft-FP64 max_err = %.3e\n", max_err);
    if (!(max_err < 1e-12)) { fprintf(stderr, "Soft-FP64 accuracy check failed!\n"); return 1; }

    // Print-only latency, no assertions: timings depend on the machine and on BAMBUSCAN_GPU_KEEPWARM
    for (DWORD gap_ms : {0u, 3u}) {
        double total_us = 0.0;
        for (int i = 0; i < 500; ++i) {
            if (gap_ms) Sleep(gap_ms);
            auto tl0 = std::chrono::steady_clock::now();
            CHECK(cudaLaunchKernel((const void *)&stub_uva_fp64, dim3(1), dim3(64), args1, 0, nullptr));
            CHECK(cudaDeviceSynchronize());
            total_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - tl0).count();
        }
        printf("   Latency launch + device sync (%lu ms gap) = %.1f us\n", (unsigned long)gap_ms, total_us / 500);
    }
    auto ts0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 500; ++i) {
        void *stream = nullptr;
        CHECK(cudaStreamCreate(&stream));
        CHECK(cudaStreamDestroy(stream));
    }
    printf("   Latency stream create + destroy = %.1f us\n",
           std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - ts0).count() / 500);

    // Test 4: Shared Memory 16x16 MatMul
    const uint32_t M = 16;
    float *dA = nullptr, *dB = nullptr, *dC = nullptr;
    CHECK(cudaMalloc((void **)&dA, M * M * sizeof(float)));
    CHECK(cudaMalloc((void **)&dB, M * M * sizeof(float)));
    CHECK(cudaMalloc((void **)&dC, M * M * sizeof(float)));
    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < M; ++c) {
            dA[r * M + c] = (float)((r + 1) * 0.5f + c * 0.25f);
            dB[r * M + c] = (float)((c + 1) * 0.75f - r * 0.125f);
        }
    }
    uint32_t n_arg = M;
    void *args2[] = { &dA, &dB, &dC, &n_arg };
    CHECK(cudaLaunchKernel((const void *)&stub_smem_matmul, dim3(1, 1, 1), dim3(16, 16, 1), args2, 0, nullptr));
    CHECK(cudaDeviceSynchronize());
    double mm_err = 0.0;
    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < M; ++c) {
            float ref = 0.0f;
            for (uint32_t k = 0; k < M; ++k) ref += dA[r * M + k] * dB[k * M + c];
            double e = fabs(dC[r * M + c] - ref);
            if (e > mm_err) mm_err = e;
        }
    }
    printf("4. Shared Memory 16x16 MatMul max_err = %.3e\n", mm_err);
    if (mm_err > 1e-4) return 1;

    // Test 5: Warp Shuffle (r|p), Ballot, lop3.b32, prmt.b32, 64-bit + float atomics
    uint32_t *d_shfl = nullptr, *d_bal = nullptr, *d_bits = nullptr;
    uint64_t *d_au64 = nullptr;
    float *d_af32 = nullptr;
    CHECK(cudaMalloc((void **)&d_shfl, 32 * sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_bal, 32 * sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_bits, 8 * sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_au64, 2 * sizeof(uint64_t)));
    CHECK(cudaMalloc((void **)&d_af32, sizeof(float)));
    d_au64[0] = 500ull; d_au64[1] = 10ull; *d_af32 = 2.0f;

    void *args3[] = { &d_shfl, &d_bal, &d_bits, &d_au64, &d_af32 };
    CHECK(cudaLaunchKernel((const void *)&stub_warp_atom_bits, dim3(1), dim3(32), args3, 0, nullptr));
    CHECK(cudaDeviceSynchronize());

    // Sum of 1..32 = 528; ballot even threads = 0x55555555; lop3/prmt exact check
    uint32_t ref_lop3 = (0xF0F00F0Fu & 0x11223344u) | (~0xF0F00F0Fu & 0xAABBCCDDu);
    uint32_t ref_prmt = 0xAA22CC44u; // bytes [7]=AA,[2]=22,[5]=CC,[0]=44 in LE {a=0x11223344, b=0xAABBCCDD}
    printf("5. shfl[0]=%u ballot[0]=0x%08x lop3=0x%08x(ref 0x%08x) prmt=0x%08x(ref 0x%08x) atom_u64=(%llu,%llu) atom_f32=%.1f\n",
           d_shfl[0], d_bal[0], d_bits[0], ref_lop3, d_bits[1], ref_prmt,
           (unsigned long long)d_au64[0], (unsigned long long)d_au64[1], *d_af32);
    if (d_shfl[0] != 528u || d_bal[0] != 0x55555555u || d_bits[0] != ref_lop3 || d_bits[1] != ref_prmt ||
        d_au64[0] != 1500ull || d_au64[1] != 42ull || fabs(*d_af32 - 50.0f) > 1e-4f) {
        fprintf(stderr, "Warp/bitops/atomics verification failed!\n");
        return 1;
    }

    // Test 6: Module globals + cudaMemcpyToSymbol + Stream Batching + Events
    void *stream = nullptr, *ev_s = nullptr, *ev_e = nullptr;
    CHECK(cudaStreamCreate(&stream));
    CHECK(cudaEventCreate(&ev_s));
    CHECK(cudaEventCreate(&ev_e));
    uint32_t *d_gout = nullptr, *d_counter = nullptr, *d_copy_dst = nullptr;
    CHECK(cudaMalloc((void **)&d_gout, 4 * sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_counter, sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_copy_dst, 4 * sizeof(uint32_t)));
    *d_counter = 100u;
    CHECK(cudaMemcpyToSymbol(&dummy_dyn, &d_counter, sizeof(void *), 0, 1));

    CHECK(cudaEventRecord(ev_s, stream));
    for (uint32_t iter = 0; iter < 16; ++iter) {
        uint32_t addv = iter;
        void *args4[] = { &d_gout, &addv };
        CHECK(cudaLaunchKernel((const void *)&stub_globals_inc, dim3(1), dim3(4), args4, 0, stream));
    }
    CHECK(cudaMemcpyAsync(d_copy_dst, d_gout, 4 * sizeof(uint32_t), 3, stream));
    CHECK(cudaEventRecord(ev_e, stream));
    CHECK(cudaEventSynchronize(ev_e));
    float elapsed_ms = 0.0f;
    CHECK(cudaEventElapsedTime(&elapsed_ms, ev_s, ev_e));
    printf("6. Batched 16x globals+MemcpyToSymbol+D2D: copy_dst=[%u,%u,%u,%u], counter=%u, elapsed=%.3f ms\n",
           d_copy_dst[0], d_copy_dst[1], d_copy_dst[2], d_copy_dst[3], *d_counter, elapsed_ms);
    if (d_copy_dst[0] != 26 || d_copy_dst[3] != 59 || *d_counter != 116) {
        fprintf(stderr, "Stream batch / globals test failed!\n");
        return 1;
    }

    // Test 7: Surface sust.b.2d + suld.b.2d
    void *cu_arr = nullptr;
    cudaChannelFormatDesc cdesc = cudaCreateChannelDesc(32, 0, 0, 0, 1);
    CHECK(cudaMallocArray(&cu_arr, &cdesc, 4, 4, 0));
    uint64_t surf = 0;
    cudaResourceDesc rdesc{};
    rdesc.resType = 0;
    rdesc.res.array.array = cu_arr;
    CHECK(cudaCreateSurfaceObject(&surf, &rdesc));
    uint32_t *d_sout = nullptr;
    CHECK(cudaMalloc((void **)&d_sout, 16 * sizeof(uint32_t)));
    void *args5[] = { &surf, &d_sout };
    CHECK(cudaLaunchKernel((const void *)&stub_surface_rw, dim3(1), dim3(4, 4, 1), args5, 0, nullptr));
    CHECK(cudaDeviceSynchronize());
    printf("7. Surface sust/suld 4x4: [0]=%u, [15]=%u (expected 100, 106)\n", d_sout[0], d_sout[15]);
    if (d_sout[0] != 100 || d_sout[15] != 106) {
        fprintf(stderr, "Surface test failed!\n");
        return 1;
    }
    CHECK(cudaDestroySurfaceObject(surf));
    CHECK(cudaFreeArray(cu_arr));

    // Test 8: >32KB Static Shared Memory Spill (40,960 B across 2 CTAs)
    struct CudaFuncAttributesProbe {
        size_t sharedSizeBytes;
        size_t constSizeBytes;
        size_t localSizeBytes;
        int maxThreadsPerBlock;
        int numRegs;
        int ptxVersion;
        int binaryVersion;
        uint8_t rest[128];
    } fattr{};
    CHECK(cudaFuncGetAttributes(&fattr, (const void *)&stub_spill_40k));
    if (fattr.sharedSizeBytes != 40960) {
        fprintf(stderr, "Expected 40960 sharedSizeBytes, got %zu\n", fattr.sharedSizeBytes);
        return 1;
    }
    uint32_t *d_spin = nullptr, *d_spout = nullptr;
    CHECK(cudaMalloc((void **)&d_spin, 128 * sizeof(uint32_t)));
    CHECK(cudaMalloc((void **)&d_spout, 128 * sizeof(uint32_t)));
    for (uint32_t i = 0; i < 128; ++i) {
        d_spin[i] = 1000u + i;
        d_spout[i] = 0u;
    }
    void *args6[] = { &d_spin, &d_spout };
    CHECK(cudaLaunchKernel((const void *)&stub_spill_40k, dim3(2), dim3(64), args6, 0, nullptr));
    CHECK(cudaDeviceSynchronize());
    for (uint32_t c = 0; c < 2; ++c) {
        for (uint32_t t = 0; t < 64; ++t) {
            uint32_t idx = c * 64u + t;
            uint32_t exp_val = (1000u + c * 64u + (t ^ 63u)) + c;
            if (d_spout[idx] != exp_val) {
                fprintf(stderr, "Spill 40K mismatch at %u: got %u expected %u\n", idx, d_spout[idx], exp_val);
                return 1;
            }
        }
    }
    printf("8. >32KB .shared Spill (40,960 B, 2x64 CTAs): [0]=%u [127]=%u OK\n", d_spout[0], d_spout[127]);
    CHECK(cudaFree(d_spin));
    CHECK(cudaFree(d_spout));

    // Large spill (>4 MiB) should be transient and released after completion rather than pinned forever.
    {
        size_t before = 0, after = 0;
        CHECK(cudaMemGetInfo(&before, &tmem));
        const uint32_t big_ctas = 400; // 400 * 40960 B = ~15.6 MiB spill buffer
        const uint32_t big_n = big_ctas * 64u;
        uint32_t *d_bin = nullptr, *d_bout = nullptr;
        CHECK(cudaMalloc((void **)&d_bin, big_n * sizeof(uint32_t)));
        CHECK(cudaMalloc((void **)&d_bout, big_n * sizeof(uint32_t)));
        for (uint32_t i = 0; i < big_n; ++i) d_bin[i] = i;
        void *bargs[] = { &d_bin, &d_bout };
        CHECK(cudaLaunchKernel((const void *)&stub_spill_40k, dim3(big_ctas), dim3(64), bargs, 0, nullptr));
        CHECK(cudaDeviceSynchronize());
        if (d_bout[(big_ctas - 1) * 64u] != (big_ctas - 1) * 64u + 63u + (big_ctas - 1)) {
            fprintf(stderr, "Large spill mismatch: got %u\n", d_bout[(big_ctas - 1) * 64u]);
            return 1;
        }
        CHECK(cudaFree(d_bin));
        CHECK(cudaFree(d_bout));
        CHECK(cudaMemGetInfo(&after, &tmem));
        if (after + 6 * 1024 * 1024 < before) {
            fprintf(stderr, "Transient large spill buffer retained %zu bytes\n", before - after);
            return 1;
        }
    }

    // Test 9: gpu_info.dll unified memory probe
    HMODULE gpuInfoMod = LoadLibraryA("gpu_info.dll");
    if (!gpuInfoMod) {
        printf("9. gpu_info.dll not on test PATH (skipped standalone load)\n");
    } else {
        typedef float (*fn_mem_t)(void);
        typedef uint8_t (*fn_enough_t)(const float *);
        auto pAvail = (fn_mem_t)(void *)GetProcAddress(gpuInfoMod, "?GetAbailableSharedGpuMemory@GpuInfo@ssi@@SAMXZ");
        auto pTotal = (fn_mem_t)(void *)GetProcAddress(gpuInfoMod, "?GetSharedGpuMemory@GpuInfo@ssi@@SAMXZ");
        auto pEnough = (fn_enough_t)(void *)GetProcAddress(gpuInfoMod, "?IsSharedGpuMemoryEnough@GpuInfo@ssi@@SA_NAEBM@Z");
        if (!pAvail || !pTotal || !pEnough) {
            fprintf(stderr, "Missing ssi::GpuInfo exports in gpu_info.dll\n");
            return 1;
        }
        float avail = pAvail();
        float total = pTotal();
        float req1224 = 1224.0f;
        uint8_t ok1224 = pEnough(&req1224);
        printf("9. gpu_info.dll: total=%.1f MiB, avail=%.1f MiB, enough(1224)=%u\n", total, avail, ok1224);
        if (!(total > 4096.0f && avail > 1224.0f && ok1224 != 0)) {
            fprintf(stderr, "gpu_info.dll returned insufficient unified memory!\n");
            return 1;
        }
        FreeLibrary(gpuInfoMod);
    }

    // Test 10: Nested VFT .func calls + per-thread Unified Memory .local stack + generic pointer
    uint32_t *d_flout = nullptr;
    CHECK(cudaMalloc((void **)&d_flout, 32 * sizeof(uint32_t)));
    for (uint32_t i = 0; i < 32; ++i) d_flout[i] = 0u;
    void *args7[] = { &d_flout };
    CHECK(cudaLaunchKernel((const void *)&stub_func_local_test, dim3(1), dim3(32), args7, 0, nullptr));
    CHECK(cudaDeviceSynchronize());
    for (uint32_t i = 0; i < 32; ++i) {
        // f_accum(tid): (tid+10+5) + (tid+10) = 2*tid + 25; caller adds caller_lmem (tid) -> 3*tid + 25
        uint32_t expv = 3u * i + 25u;
        if (d_flout[i] != expv) {
            fprintf(stderr, "VFT + .local test mismatch at %u: got %u expected %u\n", i, d_flout[i], expv);
            return 1;
        }
    }
    printf("10. Nested VFT .func + Unified Memory .local stack (32 threads): [0]=%u, [31]=%u OK\n", d_flout[0], d_flout[31]);
    CHECK(cudaFree(d_flout));

    // Test 11: cudaMemcpy2DToArray with width_bytes < pitch + suld.b.2d verification
    {
        void *arr11 = nullptr;
        cudaChannelFormatDesc cdesc11 = cudaCreateChannelDesc(32, 0, 0, 0, 1);
        CHECK(cudaMallocArray(&arr11, &cdesc11, 8, 4, 0));
        cudaChannelFormatDesc probe11{};
        CHECK(cudaGetChannelDesc(&probe11, arr11));
        if (probe11.x != 32 || probe11.y != 0 || probe11.z != 0 || probe11.w != 0 || probe11.f != 1) {
            fprintf(stderr, "Test 11 cudaGetChannelDesc mismatch: {%d,%d,%d,%d,%d}\n",
                    probe11.x, probe11.y, probe11.z, probe11.w, probe11.f);
            return 1;
        }
        // Source 5 u32s per row (spitch=20), copy 3 u32s (width=12 < array pitch=32) for 3 rows into (wOff=8, hOff=1)
        uint32_t host2d[3 * 5] = {};
        for (uint32_t r = 0; r < 3; ++r) {
            for (uint32_t c = 0; c < 5; ++c) {
                host2d[r * 5 + c] = 2000u + r * 100u + c;
            }
        }
        CHECK(cudaMemcpy2DToArray(arr11, 8, 1, host2d, 5 * sizeof(uint32_t), 3 * sizeof(uint32_t), 3, 1));
        uint64_t surf11 = 0;
        cudaResourceDesc rd11{};
        rd11.resType = 0;
        rd11.res.array.array = arr11;
        CHECK(cudaCreateSurfaceObject(&surf11, &rd11));
        uint32_t *d_r11 = nullptr;
        CHECK(cudaMalloc((void **)&d_r11, 8 * 4 * sizeof(uint32_t)));
        uint32_t w11 = 8;
        void *args11[] = { &surf11, &d_r11, &w11 };
        CHECK(cudaLaunchKernel((const void *)&stub_surface_read, dim3(1), dim3(8, 4, 1), args11, 0, nullptr));
        CHECK(cudaDeviceSynchronize());
        for (uint32_t y = 0; y < 4; ++y) {
            for (uint32_t x = 0; x < 8; ++x) {
                uint32_t got = d_r11[y * 8 + x];
                uint32_t exp = (y >= 1 && y <= 3 && x >= 2 && x <= 4)
                    ? (2000u + (y - 1) * 100u + (x - 2))
                    : 0u;
                if (got != exp) {
                    fprintf(stderr, "Test 11 Memcpy2DToArray mismatch at (%u,%u): got %u expected %u\n",
                            x, y, got, exp);
                    return 1;
                }
            }
        }
        printf("11. cudaMemcpy2DToArray (width=12 < pitch=32) + suld.b.2d: (2,1)=%u (4,3)=%u OK\n",
               d_r11[1 * 8 + 2], d_r11[3 * 8 + 4]);
        CHECK(cudaFree(d_r11));
        CHECK(cudaDestroySurfaceObject(surf11));
        CHECK(cudaFreeArray(arr11));
    }

    // Test 12: CUDA-OpenGL Interop (WGL context + GL_TEXTURE_2D GL_R32F 4x4 + sust.b.2d -> glGetTexImage)
    {
        HWND hwnd = CreateWindowExA(0, "STATIC", "bs_wgl_interop_test", WS_POPUP,
                                    0, 0, 16, 16, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
        if (!hwnd) { fprintf(stderr, "Test 12 CreateWindowExA failed (%lu)\n", GetLastError()); return 1; }
        HDC hdc = GetDC(hwnd);
        if (!hdc) { fprintf(stderr, "Test 12 GetDC failed\n"); DestroyWindow(hwnd); return 1; }
        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof(pfd);
        pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        pfd.iPixelType = PFD_TYPE_RGBA;
        pfd.cColorBits = 32;
        pfd.cAlphaBits = 8;
        pfd.iLayerType = PFD_MAIN_PLANE;
        int pf = ChoosePixelFormat(hdc, &pfd);
        if (!pf || !SetPixelFormat(hdc, pf, &pfd)) {
            fprintf(stderr, "Test 12 Choose/SetPixelFormat failed (%lu)\n", GetLastError());
            ReleaseDC(hwnd, hdc); DestroyWindow(hwnd); return 1;
        }
        HGLRC glrc = wglCreateContext(hdc);
        if (!glrc || !wglMakeCurrent(hdc, glrc)) {
            fprintf(stderr, "Test 12 wglCreateContext/MakeCurrent failed (%lu)\n", GetLastError());
            if (glrc) wglDeleteContext(glrc);
            ReleaseDC(hwnd, hdc); DestroyWindow(hwnd); return 1;
        }

        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        uint32_t init_tex[16] = {};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 4, 4, 0, GL_RED, GL_FLOAT, init_tex);
        glBindTexture(GL_TEXTURE_2D, 0);

        void *gl_res = nullptr;
        CHECK(cudaGraphicsGLRegisterImage(&gl_res, tex, GL_TEXTURE_2D, 2 /* WriteDiscard */));
        CHECK(cudaGraphicsMapResources(1, &gl_res, nullptr));
        void *gl_arr = nullptr;
        CHECK(cudaGraphicsSubResourceGetMappedArray(&gl_arr, gl_res, 0, 0));
        cudaChannelFormatDesc gdesc{};
        CHECK(cudaGetChannelDesc(&gdesc, gl_arr));
        if (gdesc.x != 32 || gdesc.y != 0 || gdesc.z != 0 || gdesc.w != 0 || gdesc.f != 2) {
            fprintf(stderr, "Test 12 GL array channel desc mismatch: {%d,%d,%d,%d,%d}\n",
                    gdesc.x, gdesc.y, gdesc.z, gdesc.w, gdesc.f);
            return 1;
        }
        uint64_t gl_surf = 0;
        cudaResourceDesc grd{};
        grd.resType = 0;
        grd.res.array.array = gl_arr;
        CHECK(cudaCreateSurfaceObject(&gl_surf, &grd));
        uint32_t *d_gl_out = nullptr;
        CHECK(cudaMalloc((void **)&d_gl_out, 16 * sizeof(uint32_t)));
        void *args_gl[] = { &gl_surf, &d_gl_out };
        CHECK(cudaLaunchKernel((const void *)&stub_surface_rw, dim3(1), dim3(4, 4, 1), args_gl, 0, nullptr));

        uint32_t gl_pixels[16] = {};
        auto read_tex = [&]() {
            memset(gl_pixels, 0, sizeof(gl_pixels));
            glBindTexture(GL_TEXTURE_2D, tex);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, gl_pixels);
            glBindTexture(GL_TEXTURE_2D, 0);
        };
        // Bambu Scan keeps its textures mapped for good, so the texture must follow each write while mapped:
        // a surface-writing kernel at the next synchronization, a copy into the array at once
        CHECK(cudaDeviceSynchronize());
        read_tex();
        for (uint32_t idx = 0; idx < 16; ++idx) {
            uint32_t exp = 100u + idx % 4 + idx / 4;
            if (gl_pixels[idx] != exp || d_gl_out[idx] != exp) {
                fprintf(stderr, "Test 12 mapped surface write not in texture at %u: gl=%u kern=%u exp=%u\n",
                        idx, gl_pixels[idx], d_gl_out[idx], exp);
                return 1;
            }
        }
        uint32_t *d_fill = nullptr;
        CHECK(cudaMalloc((void **)&d_fill, 16 * sizeof(uint32_t)));
        for (uint32_t idx = 0; idx < 16; ++idx) d_fill[idx] = 500u + idx;
        CHECK(cudaMemcpyToArray(gl_arr, 0, 0, d_fill, 16 * sizeof(uint32_t), 3 /* DeviceToDevice */));
        read_tex();
        for (uint32_t idx = 0; idx < 16; ++idx) {
            if (gl_pixels[idx] != 500u + idx) {
                fprintf(stderr, "Test 12 mapped array copy not in texture at %u: gl=%u\n", idx, gl_pixels[idx]);
                return 1;
            }
        }
        d_fill[0] = 777u;
        CHECK(cudaMemcpyToArray(gl_arr, 0, 0, d_fill, 16 * sizeof(uint32_t), 3 /* DeviceToDevice */));
        CHECK(cudaGraphicsUnmapResources(1, &gl_res, nullptr));
        read_tex();
        if (gl_pixels[0] != 777u || gl_pixels[15] != 515u) {
            fprintf(stderr, "Test 12 unmap mismatch: gl[0]=%u gl[15]=%u\n", gl_pixels[0], gl_pixels[15]);
            return 1;
        }
        printf("12. CUDA-GL Interop 4x4 GL_R32F, live while mapped: gl[0]=%u gl[15]=%u OK\n", gl_pixels[0], gl_pixels[15]);

        // Unmap itself is the first synchronization after this surface write.
        CHECK(cudaGraphicsMapResources(1, &gl_res, nullptr));
        CHECK(cudaDestroySurfaceObject(gl_surf));
        CHECK(cudaCreateSurfaceObject(&gl_surf, &grd));
        CHECK(cudaLaunchKernel((const void *)&stub_surface_rw, dim3(1), dim3(4, 4, 1), args_gl, 0, nullptr));
        CHECK(cudaGraphicsUnmapResources(1, &gl_res, nullptr));
        read_tex();
        if (gl_pixels[0] != 100u || gl_pixels[15] != 106u) {
            fprintf(stderr, "Test 12 dirty unmap mismatch: gl[0]=%u gl[15]=%u\n", gl_pixels[0], gl_pixels[15]);
            return 1;
        }

        CHECK(cudaFree(d_fill));
        CHECK(cudaFree(d_gl_out));
        CHECK(cudaDestroySurfaceObject(gl_surf));
        CHECK(cudaGraphicsUnregisterResource(gl_res));
        glDeleteTextures(1, &tex);
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(glrc);
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
    }

    CHECK(cudaEventDestroy(ev_s));
    CHECK(cudaEventDestroy(ev_e));
    CHECK(cudaStreamDestroy(stream));
    CHECK(cudaFree(pkt)); CHECK(cudaFree(in_a)); CHECK(cudaFree(in_b)); CHECK(cudaFree(out_c));
    CHECK(cudaFree(dA)); CHECK(cudaFree(dB)); CHECK(cudaFree(dC));
    CHECK(cudaFree(d_shfl)); CHECK(cudaFree(d_bal)); CHECK(cudaFree(d_bits));
    CHECK(cudaFree(d_au64)); CHECK(cudaFree(d_af32));
    CHECK(cudaFree(d_gout)); CHECK(cudaFree(d_counter)); CHECK(cudaFree(d_copy_dst));
    CHECK(cudaFree(d_sout));

    // Test 13: cudaDeviceReset reclaims unreleased GPU buffers/streams/events and keeps registered kernels usable.
    {
        size_t before = 0, after = 0;
        CHECK(cudaMemGetInfo(&before, &tmem));
        void *leaked_buf = nullptr, *leaked_stream = nullptr, *leaked_ev = nullptr;
        CHECK(cudaMalloc(&leaked_buf, 16 * 1024 * 1024));
        CHECK(cudaStreamCreate(&leaked_stream));
        CHECK(cudaEventCreate(&leaked_ev));
        CHECK(cudaEventRecord(leaked_ev, leaked_stream));
        CHECK(cudaDeviceReset());
        CHECK(cudaMemGetInfo(&after, &tmem));
        if (after + 8 * 1024 * 1024 < before) {
            fprintf(stderr, "cudaDeviceReset retained %zu bytes\n", before - after);
            return 1;
        }
        // Verify registered kernel still executes cleanly after cudaDeviceReset.
        UvaPacket *rpkt = nullptr;
        float *ra = nullptr;
        double *rb = nullptr, *rc = nullptr;
        CHECK(cudaMalloc((void **)&rpkt, sizeof(UvaPacket)));
        CHECK(cudaMalloc((void **)&ra, 4 * sizeof(float)));
        CHECK(cudaMalloc((void **)&rb, 4 * sizeof(double)));
        CHECK(cudaMalloc((void **)&rc, 4 * sizeof(double)));
        for (int i = 0; i < 4; ++i) { ra[i] = 3.0f; rb[i] = 4.0; rc[i] = 0.0; }
        rpkt->in_a = ra; rpkt->in_b = rb; rpkt->out_c = rc; rpkt->n = 4;
        void *rargs[] = { &rpkt };
        CHECK(cudaLaunchKernel((const void *)&stub_uva_fp64, dim3(1), dim3(4), rargs, 0, nullptr));
        CHECK(cudaDeviceSynchronize());
        double exp = 5.0 * 1.125 - 4.0 / 3.0;
        if (fabs(rc[0] - exp) > 1e-12) {
            fprintf(stderr, "Post-reset kernel failed: got %.12f exp %.12f\n", rc[0], exp);
            return 1;
        }
        CHECK(cudaFree(rpkt)); CHECK(cudaFree(ra)); CHECK(cudaFree(rb)); CHECK(cudaFree(rc));
        printf("13. cudaDeviceReset resource reclamation + post-reset kernel OK\n");
    }

    __cudaUnregisterFatBinary(h);

    printf("ALL WINE CUDA TESTS PASSED!\n");
    return 0;
}
