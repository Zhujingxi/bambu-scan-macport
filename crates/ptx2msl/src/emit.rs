use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;

use crate::ast::*;
use crate::cfg::{build_cfg, collect_regs_op, collect_used_regs_in_nodes, FunctionCfg, Node, TermKind};
use crate::parser::sanitize_ident;
use crate::soft_fp64::MSL_SOFT_FP64_HELPERS;

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct CompiledParam {
    pub offset: u32,
    pub size_bytes: u32,
    pub align_bytes: u32,
    pub is_pointer: bool,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct CompiledKernel {
    pub name: String,
    pub msl_name: String,
    pub param_total_bytes: u32,
    pub params: Vec<CompiledParam>,
    pub static_shared_bytes: u32,
    pub spilled_shared_bytes: u32,
    pub local_bytes: u32,
    pub max_threads_per_block: u32,
    pub uses_dyn_shared: bool,
    pub uses_surfaces: bool,
    pub uses_locks: bool,
    pub compile_ok: bool,
    pub error_message: Option<String>,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct CompiledSymbol {
    pub name: String,
    pub offset: u64,
    pub size_bytes: u64,
    pub space: u32, // 0 = global, 1 = const
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct CompiledModule {
    pub ok: bool,
    #[serde(skip)]
    pub msl_source: String,
    pub error_message: Option<String>,
    pub ptx_version_major: u32,
    pub ptx_version_minor: u32,
    pub sm_arch: u32,
    pub module_data_bytes: u64,
    pub module_data_init: Vec<u8>,
    pub symbols: Vec<CompiledSymbol>,
    pub kernels: Vec<CompiledKernel>,
}

const MAX_STATIC_SHARED_BYTES: u32 = 32768;

const MSL_HEADER: &str = r#"#include <metal_stdlib>
#include <metal_atomic>
#include <metal_simdgroup>
using namespace metal;
"#;

const MSL_PREAMBLE_HEAD: &str = r#"
constant ulong _BS_PTR_TAG_MASK   = 0xFF00000000000000ul;
constant ulong _BS_PTR_TAG_GLOBAL = 0x00ul;
constant ulong _BS_PTR_TAG_SHARED = 0x01ul;
constant ulong _BS_PTR_TAG_LOCAL  = 0x02ul;
constant ulong _BS_PTR_TAG_CONST  = 0x03ul;
constant ulong _BS_PTR_TAG_PARAM  = 0x04ul;

struct BsSurfaceDesc {
    ulong gpu_va;
    uint  width;
    uint  height;
    uint  depth;
    uint  pitch_bytes;
    uint  element_bytes;
    uint  channels;
    uint  format_kind;
    uint  filter_mode;
    uint  address_mode;
    uint  normalized;
    uint  dim;
    uint  reserved;
};
"#;

const MSL_PTX_CTX_NO_VFT: &str = r#"
struct _PtxCtx {
    constant uchar*           params;
    device uchar*             consts;
    device const BsSurfaceDesc* surfaces;
    device atomic_uint*       locks;
    threadgroup uchar*        static_smem;
    threadgroup uchar*        dyn_smem;
    device uchar*             spill_smem;
    threadgroup atomic_uint*  bar_red;
    threadgroup atomic_uint*  smem_lock;
    device uchar*             lmem;
    uint                      lmem_base;
    uint3                     tid;
    uint3                     ntid;
    uint3                     ctaid;
    uint3                     nctaid;
    uint                      lid;
    uint                      laneid;
    uint                      warpid;
    bool                      is_spilled;
};
"#;

const MSL_PTX_CTX_WITH_VFT: &str = r#"
struct _PtxCtx;
struct _PtxCtx {
    constant uchar*           params;
    device uchar*             consts;
    device const BsSurfaceDesc* surfaces;
    device atomic_uint*       locks;
    threadgroup uchar*        static_smem;
    threadgroup uchar*        dyn_smem;
    device uchar*             spill_smem;
    threadgroup atomic_uint*  bar_red;
    threadgroup atomic_uint*  smem_lock;
    device uchar*             lmem;
    visible_function_table<void(thread _PtxCtx&, device uchar*)> vft;
    uint                      lmem_base;
    uint3                     tid;
    uint3                     ntid;
    uint3                     ctaid;
    uint3                     nctaid;
    uint                      lid;
    uint                      laneid;
    uint                      warpid;
    bool                      is_spilled;
};
"#;

const MSL_PREAMBLE: &str = r#"

inline uint _ptx_lop3(uint a, uint b, uint c, uint lut) {
    uint r = 0u;
    if ((lut & 0x01u) != 0u) r |= (~a & ~b & ~c);
    if ((lut & 0x02u) != 0u) r |= (~a & ~b &  c);
    if ((lut & 0x04u) != 0u) r |= (~a &  b & ~c);
    if ((lut & 0x08u) != 0u) r |= (~a &  b &  c);
    if ((lut & 0x10u) != 0u) r |= ( a & ~b & ~c);
    if ((lut & 0x20u) != 0u) r |= ( a & ~b &  c);
    if ((lut & 0x40u) != 0u) r |= ( a &  b & ~c);
    if ((lut & 0x80u) != 0u) r |= ( a &  b &  c);
    return r;
}

inline uint _ptx_prmt(uint a, uint b, uint sel, int mode) {
    // Bytes 0..3 from a, 4..7 from b
    uchar bytes[8];
    bytes[0] = (uchar)(a & 0xFFu);
    bytes[1] = (uchar)((a >> 8) & 0xFFu);
    bytes[2] = (uchar)((a >> 16) & 0xFFu);
    bytes[3] = (uchar)((a >> 24) & 0xFFu);
    bytes[4] = (uchar)(b & 0xFFu);
    bytes[5] = (uchar)((b >> 8) & 0xFFu);
    bytes[6] = (uchar)((b >> 16) & 0xFFu);
    bytes[7] = (uchar)((b >> 24) & 0xFFu);
    uint out = 0u;
    for (int i = 0; i < 4; ++i) {
        uint s = (sel >> (i * 4)) & 0xFu;
        uint idx = s & 0x7u;
        bool sign_ext = (s & 0x8u) != 0u;
        uchar bv = bytes[idx];
        if (sign_ext && mode == 0) {
            bv = ((bv & 0x80u) != 0u) ? (uchar)0xFFu : (uchar)0x00u;
        }
        out |= ((uint)bv) << (i * 8);
    }
    return out;
}

inline uint _ptx_bfe_u32(uint a, uint pos, uint len) {
    if (len == 0u || pos >= 32u) return 0u;
    uint l = (pos + len > 32u) ? (32u - pos) : len;
    uint mask = (l == 32u) ? 0xFFFFFFFFu : ((1u << l) - 1u);
    return (a >> pos) & mask;
}

inline int _ptx_bfe_s32(int a, uint pos, uint len) {
    if (len == 0u) return 0;
    if (pos >= 32u) return (a < 0) ? -1 : 0;
    uint l = (pos + len > 32u) ? (32u - pos) : len;
    uint u = ((uint)a) >> pos;
    if (l < 32u) {
        uint sign_bit = 1u << (l - 1u);
        uint mask = (1u << l) - 1u;
        u &= mask;
        if ((u & sign_bit) != 0u) u |= ~mask;
    }
    return (int)u;
}

inline uint _ptx_bfi_u32(uint f, uint a, uint pos, uint len) {
    if (len == 0u || pos >= 32u) return a;
    uint l = (pos + len > 32u) ? (32u - pos) : len;
    uint mask = (l == 32u) ? 0xFFFFFFFFu : (((1u << l) - 1u) << pos);
    return (a & ~mask) | ((f << pos) & mask);
}

inline ulong _ptx_bfi_u64(ulong f, ulong a, uint pos, uint len) {
    if (len == 0u || pos >= 64u) return a;
    uint l = (pos + len > 64u) ? (64u - pos) : len;
    ulong mask = (l == 64u) ? 0xFFFFFFFFFFFFFFFFul : (((1ul << l) - 1ul) << pos);
    return (a & ~mask) | ((f << pos) & mask);
}

inline uint _ptx_dp4a(uint a, uint b, uint c, bool sa, bool sb) {
    int acc = (int)c;
    for (int i = 0; i < 4; ++i) {
        int va = sa ? (int)(char)((a >> (i * 8)) & 0xFFu) : (int)(uchar)((a >> (i * 8)) & 0xFFu);
        int vb = sb ? (int)(char)((b >> (i * 8)) & 0xFFu) : (int)(uchar)((b >> (i * 8)) & 0xFFu);
        acc += va * vb;
    }
    return (uint)acc;
}

inline uint _ptx_shfl_u32(uint val, uint bval, uint cval, int mode, uint lane, thread bool &pred_out) {
    uint segmask = (cval >> 8) & 0x1Fu;
    uint clamp = cval & 0x1Fu;
    uint src = lane;
    bool p = false;
    if (mode == 0) { // idx
        uint min_l = lane & segmask;
        uint max_l = min_l | (clamp & ~segmask);
        uint j = min_l | (bval & ~segmask);
        p = (j <= max_l);
        src = p ? j : lane;
    } else if (mode == 1) { // up
        uint min_l = (lane & segmask) | (clamp & ~segmask);
        int j = (int)lane - (int)(bval & 0x1Fu);
        p = (j >= (int)min_l);
        src = p ? (uint)j : lane;
    } else if (mode == 2) { // down
        uint max_l = (lane & segmask) | (clamp & ~segmask);
        int j = (int)lane + (int)(bval & 0x1Fu);
        p = (j <= (int)max_l);
        src = p ? (uint)j : lane;
    } else { // bfly
        uint max_l = (lane & segmask) | (clamp & ~segmask);
        uint j = lane ^ (bval & 0x1Fu);
        p = (j <= max_l);
        src = p ? j : lane;
    }
    pred_out = p;
    return simd_shuffle(val, (ushort)src);
}

inline uint _ptx_bar_red(_PtxCtx ctx, uint lid, bool pred, int op) {
    if (lid == 0u) {
        atomic_store_explicit(ctx.bar_red, (op == 0) ? 1u : 0u, memory_order_relaxed);
    }
    if (ctx.is_spilled) {
        threadgroup_barrier(mem_flags::mem_device_and_threadgroup);
    } else {
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (op == 0) {
        atomic_fetch_and_explicit(ctx.bar_red, pred ? 1u : 0u, memory_order_relaxed);
    } else if (op == 1) {
        atomic_fetch_or_explicit(ctx.bar_red, pred ? 1u : 0u, memory_order_relaxed);
    } else {
        if (pred) atomic_fetch_add_explicit(ctx.bar_red, 1u, memory_order_relaxed);
    }
    if (ctx.is_spilled) {
        threadgroup_barrier(mem_flags::mem_device_and_threadgroup);
    } else {
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    return atomic_load_explicit(ctx.bar_red, memory_order_relaxed);
}

// Branchless unaligned-safe memory readers & writers via packed_uchar vectors
template <typename T> inline T _ptx_read_bytes_dev(device const uchar* p);
template <> inline uchar  _ptx_read_bytes_dev<uchar>(device const uchar* p)  { return p[0]; }
template <> inline char   _ptx_read_bytes_dev<char>(device const uchar* p)   { return (char)p[0]; }
template <> inline ushort _ptx_read_bytes_dev<ushort>(device const uchar* p) { return as_type<ushort>(*(device const packed_uchar2*)p); }
template <> inline short  _ptx_read_bytes_dev<short>(device const uchar* p)  { return as_type<short>(*(device const packed_uchar2*)p); }
template <> inline uint   _ptx_read_bytes_dev<uint>(device const uchar* p)   { return as_type<uint>(*(device const packed_uchar4*)p); }
template <> inline int    _ptx_read_bytes_dev<int>(device const uchar* p)    { return as_type<int>(*(device const packed_uchar4*)p); }
template <> inline float  _ptx_read_bytes_dev<float>(device const uchar* p)  { return as_type<float>(*(device const packed_uchar4*)p); }
template <> inline ulong  _ptx_read_bytes_dev<ulong>(device const uchar* p)  {
    return as_type<ulong>(uint2(as_type<uint>(*(device const packed_uchar4*)p),
                                as_type<uint>(*(device const packed_uchar4*)(p + 4))));
}
template <> inline long   _ptx_read_bytes_dev<long>(device const uchar* p)   { return as_type<long>(_ptx_read_bytes_dev<ulong>(p)); }

template <typename T> inline T _ptx_read_bytes_const(constant uchar* p);
template <> inline uchar  _ptx_read_bytes_const<uchar>(constant uchar* p)  { return p[0]; }
template <> inline char   _ptx_read_bytes_const<char>(constant uchar* p)   { return (char)p[0]; }
template <> inline ushort _ptx_read_bytes_const<ushort>(constant uchar* p) { return as_type<ushort>(*(constant packed_uchar2*)p); }
template <> inline short  _ptx_read_bytes_const<short>(constant uchar* p)  { return as_type<short>(*(constant packed_uchar2*)p); }
template <> inline uint   _ptx_read_bytes_const<uint>(constant uchar* p)   { return as_type<uint>(*(constant packed_uchar4*)p); }
template <> inline int    _ptx_read_bytes_const<int>(constant uchar* p)    { return as_type<int>(*(constant packed_uchar4*)p); }
template <> inline float  _ptx_read_bytes_const<float>(constant uchar* p)  { return as_type<float>(*(constant packed_uchar4*)p); }
template <> inline ulong  _ptx_read_bytes_const<ulong>(constant uchar* p)  {
    return as_type<ulong>(uint2(as_type<uint>(*(constant packed_uchar4*)p),
                                as_type<uint>(*(constant packed_uchar4*)(p + 4))));
}
template <> inline long   _ptx_read_bytes_const<long>(constant uchar* p)   { return as_type<long>(_ptx_read_bytes_const<ulong>(p)); }

template <typename T> inline T _ptx_read_bytes_tg(threadgroup const uchar* p);
template <> inline uchar  _ptx_read_bytes_tg<uchar>(threadgroup const uchar* p)  { return p[0]; }
template <> inline char   _ptx_read_bytes_tg<char>(threadgroup const uchar* p)   { return (char)p[0]; }
template <> inline ushort _ptx_read_bytes_tg<ushort>(threadgroup const uchar* p) { return as_type<ushort>(*(threadgroup const packed_uchar2*)p); }
template <> inline short  _ptx_read_bytes_tg<short>(threadgroup const uchar* p)  { return as_type<short>(*(threadgroup const packed_uchar2*)p); }
template <> inline uint   _ptx_read_bytes_tg<uint>(threadgroup const uchar* p)   { return as_type<uint>(*(threadgroup const packed_uchar4*)p); }
template <> inline int    _ptx_read_bytes_tg<int>(threadgroup const uchar* p)    { return as_type<int>(*(threadgroup const packed_uchar4*)p); }
template <> inline float  _ptx_read_bytes_tg<float>(threadgroup const uchar* p)  { return as_type<float>(*(threadgroup const packed_uchar4*)p); }
template <> inline ulong  _ptx_read_bytes_tg<ulong>(threadgroup const uchar* p)  {
    return as_type<ulong>(uint2(as_type<uint>(*(threadgroup const packed_uchar4*)p),
                                as_type<uint>(*(threadgroup const packed_uchar4*)(p + 4))));
}
template <> inline long   _ptx_read_bytes_tg<long>(threadgroup const uchar* p)   { return as_type<long>(_ptx_read_bytes_tg<ulong>(p)); }

template <typename T> inline T _ptx_read_bytes_thr(thread const uchar* p);
template <> inline uchar  _ptx_read_bytes_thr<uchar>(thread const uchar* p)  { return p[0]; }
template <> inline char   _ptx_read_bytes_thr<char>(thread const uchar* p)   { return (char)p[0]; }
template <> inline ushort _ptx_read_bytes_thr<ushort>(thread const uchar* p) { return as_type<ushort>(*(thread const packed_uchar2*)p); }
template <> inline short  _ptx_read_bytes_thr<short>(thread const uchar* p)  { return as_type<short>(*(thread const packed_uchar2*)p); }
template <> inline uint   _ptx_read_bytes_thr<uint>(thread const uchar* p)   { return as_type<uint>(*(thread const packed_uchar4*)p); }
template <> inline int    _ptx_read_bytes_thr<int>(thread const uchar* p)    { return as_type<int>(*(thread const packed_uchar4*)p); }
template <> inline float  _ptx_read_bytes_thr<float>(thread const uchar* p)  { return as_type<float>(*(thread const packed_uchar4*)p); }
template <> inline ulong  _ptx_read_bytes_thr<ulong>(thread const uchar* p)  {
    return as_type<ulong>(uint2(as_type<uint>(*(thread const packed_uchar4*)p),
                                as_type<uint>(*(thread const packed_uchar4*)(p + 4))));
}
template <> inline long   _ptx_read_bytes_thr<long>(thread const uchar* p)   { return as_type<long>(_ptx_read_bytes_thr<ulong>(p)); }

template <typename T> inline void _ptx_write_bytes_dev(device uchar* p, T v);
template <> inline void _ptx_write_bytes_dev<uchar>(device uchar* p, uchar v)   { p[0] = v; }
template <> inline void _ptx_write_bytes_dev<char>(device uchar* p, char v)     { p[0] = (uchar)v; }
template <> inline void _ptx_write_bytes_dev<ushort>(device uchar* p, ushort v) { *(device packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_dev<short>(device uchar* p, short v)   { *(device packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_dev<uint>(device uchar* p, uint v)     { *(device packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_dev<int>(device uchar* p, int v)       { *(device packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_dev<float>(device uchar* p, float v)   { *(device packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_dev<ulong>(device uchar* p, ulong v)   {
    uint2 _u = as_type<uint2>(v);
    *(device packed_uchar4*)p = as_type<packed_uchar4>(_u.x);
    *(device packed_uchar4*)(p + 4) = as_type<packed_uchar4>(_u.y);
}
template <> inline void _ptx_write_bytes_dev<long>(device uchar* p, long v)     { _ptx_write_bytes_dev<ulong>(p, as_type<ulong>(v)); }

template <typename T> inline void _ptx_write_bytes_tg(threadgroup uchar* p, T v);
template <> inline void _ptx_write_bytes_tg<uchar>(threadgroup uchar* p, uchar v)   { p[0] = v; }
template <> inline void _ptx_write_bytes_tg<char>(threadgroup uchar* p, char v)     { p[0] = (uchar)v; }
template <> inline void _ptx_write_bytes_tg<ushort>(threadgroup uchar* p, ushort v) { *(threadgroup packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_tg<short>(threadgroup uchar* p, short v)   { *(threadgroup packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_tg<uint>(threadgroup uchar* p, uint v)     { *(threadgroup packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_tg<int>(threadgroup uchar* p, int v)       { *(threadgroup packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_tg<float>(threadgroup uchar* p, float v)   { *(threadgroup packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_tg<ulong>(threadgroup uchar* p, ulong v)   {
    uint2 _u = as_type<uint2>(v);
    *(threadgroup packed_uchar4*)p = as_type<packed_uchar4>(_u.x);
    *(threadgroup packed_uchar4*)(p + 4) = as_type<packed_uchar4>(_u.y);
}
template <> inline void _ptx_write_bytes_tg<long>(threadgroup uchar* p, long v)     { _ptx_write_bytes_tg<ulong>(p, as_type<ulong>(v)); }

template <typename T> inline void _ptx_write_bytes_thr(thread uchar* p, T v);
template <> inline void _ptx_write_bytes_thr<uchar>(thread uchar* p, uchar v)   { p[0] = v; }
template <> inline void _ptx_write_bytes_thr<char>(thread uchar* p, char v)     { p[0] = (uchar)v; }
template <> inline void _ptx_write_bytes_thr<ushort>(thread uchar* p, ushort v) { *(thread packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_thr<short>(thread uchar* p, short v)   { *(thread packed_uchar2*)p = as_type<packed_uchar2>(v); }
template <> inline void _ptx_write_bytes_thr<uint>(thread uchar* p, uint v)     { *(thread packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_thr<int>(thread uchar* p, int v)       { *(thread packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_thr<float>(thread uchar* p, float v)   { *(thread packed_uchar4*)p = as_type<packed_uchar4>(v); }
template <> inline void _ptx_write_bytes_thr<ulong>(thread uchar* p, ulong v)   {
    uint2 _u = as_type<uint2>(v);
    *(thread packed_uchar4*)p = as_type<packed_uchar4>(_u.x);
    *(thread packed_uchar4*)(p + 4) = as_type<packed_uchar4>(_u.y);
}
template <> inline void _ptx_write_bytes_thr<long>(thread uchar* p, long v)     { _ptx_write_bytes_thr<ulong>(p, as_type<ulong>(v)); }

inline bool _ptx_is_spill_shared(ulong raw_off) {
    return (raw_off & 0x40000000ul) != 0ul && (raw_off & 0x80000000ul) == 0ul;
}

inline threadgroup uchar* _ptx_smem_ptr(_PtxCtx ctx, ulong off) {
    uint u = (uint)(off & 0xFFFFFFFFul);
    return ((u & 0x80000000u) != 0u) ? (ctx.dyn_smem + (u & 0x7FFFFFFFu)) : (ctx.static_smem + (u & 0x3FFFFFFFu));
}

template <typename T>
inline T _ptx_ld_generic(_PtxCtx ctx, ulong addr) {
    ulong tag = addr >> 56;
    ulong raw = addr & ~_BS_PTR_TAG_MASK;
    if (tag == _BS_PTR_TAG_SHARED) {
        if (_ptx_is_spill_shared(raw)) return _ptx_read_bytes_dev<T>(ctx.spill_smem + (raw & 0x3FFFFFFFul));
        return _ptx_read_bytes_tg<T>(_ptx_smem_ptr(ctx, raw));
    }
    if (tag == _BS_PTR_TAG_LOCAL)  return _ptx_read_bytes_dev<T>(ctx.lmem + (uint)raw);
    if (tag == _BS_PTR_TAG_CONST)  return _ptx_read_bytes_dev<T>(ctx.consts + raw);
    if (tag == _BS_PTR_TAG_PARAM)  return _ptx_read_bytes_const<T>(ctx.params + (uint)raw);
    return _ptx_read_bytes_dev<T>((device const uchar*)addr);
}

template <typename T>
inline void _ptx_st_generic(_PtxCtx ctx, ulong addr, T v) {
    ulong tag = addr >> 56;
    ulong raw = addr & ~_BS_PTR_TAG_MASK;
    if (tag == _BS_PTR_TAG_SHARED) {
        if (_ptx_is_spill_shared(raw)) { _ptx_write_bytes_dev<T>(ctx.spill_smem + (raw & 0x3FFFFFFFul), v); return; }
        _ptx_write_bytes_tg<T>(_ptx_smem_ptr(ctx, raw), v);
        return;
    }
    if (tag == _BS_PTR_TAG_LOCAL)  { _ptx_write_bytes_dev<T>(ctx.lmem + (uint)raw, v); return; }
    if (tag == _BS_PTR_TAG_CONST)  { _ptx_write_bytes_dev<T>(ctx.consts + raw, v); return; }
    _ptx_write_bytes_dev<T>((device uchar*)addr, v);
}

template <typename T>
inline T _ptx_ld_shared_spilled(_PtxCtx ctx, ulong off) {
    uint u = (uint)(off & 0xFFFFFFFFul);
    if ((u & 0x80000000u) != 0u) return _ptx_read_bytes_tg<T>(ctx.dyn_smem + (u & 0x7FFFFFFFu));
    return _ptx_read_bytes_dev<T>(ctx.spill_smem + (u & 0x3FFFFFFFu));
}

template <typename T>
inline void _ptx_st_shared_spilled(_PtxCtx ctx, ulong off, T v) {
    uint u = (uint)(off & 0xFFFFFFFFul);
    if ((u & 0x80000000u) != 0u) { _ptx_write_bytes_tg<T>(ctx.dyn_smem + (u & 0x7FFFFFFFu), v); return; }
    _ptx_write_bytes_dev<T>(ctx.spill_smem + (u & 0x3FFFFFFFu), v);
}

inline uint _ptx_ld_volatile_dev_u32(device const uchar* p) {
    if ((((ulong)p) & 3ul) == 0ul) {
        return atomic_load_explicit((device atomic_uint*)(ulong)p, memory_order_relaxed);
    }
    return _ptx_read_bytes_dev<uint>(p);
}
inline ulong _ptx_ld_volatile_dev_u64(_PtxCtx ctx, device const uchar* p) {
    if ((((ulong)p) & 7ul) == 0ul) {
        uint h = (uint)((((ulong)p) >> 3) ^ (((ulong)p) >> 15)) & 4095u;
        device atomic_uint* lk = &ctx.locks[h];
        ulong res = 0ul;
        bool done = false;
        while (simd_any(!done)) {
            if (!done) {
                uint exp = 0u;
                if (atomic_compare_exchange_weak_explicit(lk, &exp, 1u, memory_order_relaxed, memory_order_relaxed)) {
                    atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                    res = *(volatile device const ulong*)p;
                    atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                    atomic_store_explicit(lk, 0u, memory_order_relaxed);
                    done = true;
                }
            }
        }
        return res;
    }
    if ((((ulong)p) & 3ul) == 0ul) {
        uint lo = atomic_load_explicit((device atomic_uint*)(ulong)p, memory_order_relaxed);
        atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
        uint hi = atomic_load_explicit((device atomic_uint*)(ulong)(p + 4), memory_order_relaxed);
        return as_type<ulong>(uint2(lo, hi));
    }
    return _ptx_read_bytes_dev<ulong>(p);
}
inline void _ptx_st_volatile_dev_u32(device uchar* p, uint v) {
    if ((((ulong)p) & 3ul) == 0ul) {
        atomic_store_explicit((device atomic_uint*)(ulong)p, v, memory_order_relaxed);
        return;
    }
    _ptx_write_bytes_dev<uint>(p, v);
}
inline void _ptx_st_volatile_dev_u64(_PtxCtx ctx, device uchar* p, ulong v) {
    if ((((ulong)p) & 7ul) == 0ul) {
        uint h = (uint)((((ulong)p) >> 3) ^ (((ulong)p) >> 15)) & 4095u;
        device atomic_uint* lk = &ctx.locks[h];
        bool done = false;
        while (simd_any(!done)) {
            if (!done) {
                uint exp = 0u;
                if (atomic_compare_exchange_weak_explicit(lk, &exp, 1u, memory_order_relaxed, memory_order_relaxed)) {
                    atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                    *(volatile device ulong*)p = v;
                    atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                    atomic_store_explicit(lk, 0u, memory_order_relaxed);
                    done = true;
                }
            }
        }
        return;
    }
    if ((((ulong)p) & 3ul) == 0ul) {
        uint2 _u = as_type<uint2>(v);
        atomic_store_explicit((device atomic_uint*)(ulong)(p + 4), _u.y, memory_order_relaxed);
        atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
        atomic_store_explicit((device atomic_uint*)(ulong)p, _u.x, memory_order_relaxed);
        return;
    }
    _ptx_write_bytes_dev<ulong>(p, v);
}

// 32-bit atomics across global / shared / generic
inline uint _ptx_atom32_dev(device uchar* p, int op, uint v1, uint v2) {
    device atomic_uint* au = (device atomic_uint*)p;
    device atomic_int* ai = (device atomic_int*)p;
    switch (op) {
        case 0: return atomic_fetch_add_explicit(au, v1, memory_order_relaxed);
        case 1: return atomic_fetch_sub_explicit(au, v1, memory_order_relaxed);
        case 2: return atomic_fetch_and_explicit(au, v1, memory_order_relaxed);
        case 3: return atomic_fetch_or_explicit(au, v1, memory_order_relaxed);
        case 4: return atomic_fetch_xor_explicit(au, v1, memory_order_relaxed);
        case 5: return atomic_fetch_min_explicit(au, v1, memory_order_relaxed);
        case 6: return (uint)atomic_fetch_min_explicit(ai, (int)v1, memory_order_relaxed);
        case 7: return atomic_fetch_max_explicit(au, v1, memory_order_relaxed);
        case 8: return (uint)atomic_fetch_max_explicit(ai, (int)v1, memory_order_relaxed);
        case 9: {
            uint old = atomic_load_explicit(au, memory_order_relaxed);
            while (!atomic_compare_exchange_weak_explicit(au, &old, v1, memory_order_relaxed, memory_order_relaxed)) {}
            return old;
        }
        case 10: {
            uint exp = v1;
            while (!atomic_compare_exchange_weak_explicit(au, &exp, v2, memory_order_relaxed, memory_order_relaxed) && exp == v1) {}
            return exp;
        }
        case 11: { // f32 add
            device atomic_float* af = (device atomic_float*)p;
            return as_type<uint>(atomic_fetch_add_explicit(af, as_type<float>(v1), memory_order_relaxed));
        }
        default: return 0u;
    }
}

inline uint _ptx_atom32_tg(threadgroup uchar* p, int op, uint v1, uint v2) {
    threadgroup atomic_uint* au = (threadgroup atomic_uint*)p;
    threadgroup atomic_int* ai = (threadgroup atomic_int*)p;
    switch (op) {
        case 0: return atomic_fetch_add_explicit(au, v1, memory_order_relaxed);
        case 1: return atomic_fetch_sub_explicit(au, v1, memory_order_relaxed);
        case 2: return atomic_fetch_and_explicit(au, v1, memory_order_relaxed);
        case 3: return atomic_fetch_or_explicit(au, v1, memory_order_relaxed);
        case 4: return atomic_fetch_xor_explicit(au, v1, memory_order_relaxed);
        case 5: return atomic_fetch_min_explicit(au, v1, memory_order_relaxed);
        case 6: return (uint)atomic_fetch_min_explicit(ai, (int)v1, memory_order_relaxed);
        case 7: return atomic_fetch_max_explicit(au, v1, memory_order_relaxed);
        case 8: return (uint)atomic_fetch_max_explicit(ai, (int)v1, memory_order_relaxed);
        case 9: {
            uint old = atomic_load_explicit(au, memory_order_relaxed);
            while (!atomic_compare_exchange_weak_explicit(au, &old, v1, memory_order_relaxed, memory_order_relaxed)) {}
            return old;
        }
        case 10: {
            uint exp = v1;
            while (!atomic_compare_exchange_weak_explicit(au, &exp, v2, memory_order_relaxed, memory_order_relaxed) && exp == v1) {}
            return exp;
        }
        case 11: { // f32 add via CAS loop on threadgroup atomic_uint
            uint old = atomic_load_explicit(au, memory_order_relaxed);
            while (true) {
                float sum = as_type<float>(old) + as_type<float>(v1);
                uint next = as_type<uint>(sum);
                if (atomic_compare_exchange_weak_explicit(au, &old, next, memory_order_relaxed, memory_order_relaxed)) {
                    return old;
                }
            }
        }
        default: return 0u;
    }
}

inline uint _ptx_atom32_gen(_PtxCtx ctx, ulong addr, int op, uint v1, uint v2) {
    ulong tag = addr >> 56;
    if (tag == _BS_PTR_TAG_SHARED) {
        ulong raw = addr & ~_BS_PTR_TAG_MASK;
        if (_ptx_is_spill_shared(raw)) return _ptx_atom32_dev(ctx.spill_smem + (raw & 0x3FFFFFFFul), op, v1, v2);
        return _ptx_atom32_tg(_ptx_smem_ptr(ctx, raw), op, v1, v2);
    }
    if (tag == _BS_PTR_TAG_LOCAL) {
        return _ptx_atom32_dev(ctx.lmem + (uint)(addr & ~_BS_PTR_TAG_MASK), op, v1, v2);
    }
    return _ptx_atom32_dev((device uchar*)(addr & ~_BS_PTR_TAG_MASK), op, v1, v2);
}

inline uint _ptx_atom32_shared_spilled(_PtxCtx ctx, ulong off, int op, uint v1, uint v2) {
    uint u = (uint)(off & 0xFFFFFFFFul);
    if ((u & 0x80000000u) != 0u) return _ptx_atom32_tg(ctx.dyn_smem + (u & 0x7FFFFFFFu), op, v1, v2);
    return _ptx_atom32_dev(ctx.spill_smem + (u & 0x3FFFFFFFu), op, v1, v2);
}

// 64-bit software CAS/exch/add/min/max/f64 atomic using striped 32-bit lock table (simd-deadlock-safe)
inline ulong _ptx_atom64_dev(_PtxCtx ctx, device uchar* p, int op, ulong v1, ulong v2) {
    uint h = (uint)((((ulong)p) >> 3) ^ (((ulong)p) >> 15)) & 4095u;
    device atomic_uint* lk = &ctx.locks[h];
    ulong res = 0ul;
    bool done = false;
    while (simd_any(!done)) {
        if (!done) {
            uint exp = 0u;
            if (atomic_compare_exchange_weak_explicit(lk, &exp, 1u, memory_order_relaxed, memory_order_relaxed)) {
                atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                ulong cur = *(volatile device ulong*)p;
                ulong next = cur;
                switch (op) {
                    case 0: next = cur + v1; break;
                    case 1: next = cur - v1; break;
                    case 2: next = cur & v1; break;
                    case 3: next = cur | v1; break;
                    case 4: next = cur ^ v1; break;
                    case 5: next = (cur < v1) ? cur : v1; break;
                    case 6: next = ((long)cur < (long)v1) ? cur : v1; break;
                    case 7: next = (cur > v1) ? cur : v1; break;
                    case 8: next = ((long)cur > (long)v1) ? cur : v1; break;
                    case 9: next = v1; break;
                    case 10: next = (cur == v1) ? v2 : cur; break;
                    case 11: next = _f64_add(cur, v1); break;
                    default: break;
                }
                if (next != cur || op == 9 || op == 10) {
                    *(volatile device ulong*)p = next;
                }
                res = cur;
                atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
                atomic_store_explicit(lk, 0u, memory_order_relaxed);
                done = true;
            }
        }
    }
    return res;
}

inline ulong _ptx_atom64_tg(_PtxCtx ctx, threadgroup uchar* p, int op, ulong v1, ulong v2) {
    ulong res = 0ul;
    bool done = false;
    while (simd_any(!done)) {
        if (!done) {
            uint exp = 0u;
            if (atomic_compare_exchange_weak_explicit(ctx.smem_lock, &exp, 1u, memory_order_relaxed, memory_order_relaxed)) {
                threadgroup_barrier(mem_flags::mem_threadgroup);
                ulong cur = *(volatile threadgroup ulong*)p;
                ulong next = cur;
                switch (op) {
                    case 0: next = cur + v1; break;
                    case 1: next = cur - v1; break;
                    case 2: next = cur & v1; break;
                    case 3: next = cur | v1; break;
                    case 4: next = cur ^ v1; break;
                    case 5: next = (cur < v1) ? cur : v1; break;
                    case 6: next = ((long)cur < (long)v1) ? cur : v1; break;
                    case 7: next = (cur > v1) ? cur : v1; break;
                    case 8: next = ((long)cur > (long)v1) ? cur : v1; break;
                    case 9: next = v1; break;
                    case 10: next = (cur == v1) ? v2 : cur; break;
                    case 11: next = _f64_add(cur, v1); break;
                    default: break;
                }
                if (next != cur || op == 9 || op == 10) {
                    *(volatile threadgroup ulong*)p = next;
                }
                res = cur;
                threadgroup_barrier(mem_flags::mem_threadgroup);
                atomic_store_explicit(ctx.smem_lock, 0u, memory_order_relaxed);
                done = true;
            }
        }
    }
    return res;
}

inline ulong _ptx_atom64_gen(_PtxCtx ctx, ulong addr, int op, ulong v1, ulong v2) {
    ulong tag = addr >> 56;
    if (tag == _BS_PTR_TAG_SHARED) {
        ulong raw = addr & ~_BS_PTR_TAG_MASK;
        if (_ptx_is_spill_shared(raw)) return _ptx_atom64_dev(ctx, ctx.spill_smem + (raw & 0x3FFFFFFFul), op, v1, v2);
        return _ptx_atom64_tg(ctx, _ptx_smem_ptr(ctx, raw), op, v1, v2);
    }
    if (tag == _BS_PTR_TAG_LOCAL) {
        return _ptx_atom64_dev(ctx, ctx.lmem + (uint)(addr & ~_BS_PTR_TAG_MASK), op, v1, v2);
    }
    return _ptx_atom64_dev(ctx, (device uchar*)(addr & ~_BS_PTR_TAG_MASK), op, v1, v2);
}

inline ulong _ptx_atom64_shared_spilled(_PtxCtx ctx, ulong off, int op, ulong v1, ulong v2) {
    uint u = (uint)(off & 0xFFFFFFFFul);
    if ((u & 0x80000000u) != 0u) return _ptx_atom64_tg(ctx, ctx.dyn_smem + (u & 0x7FFFFFFFu), op, v1, v2);
    return _ptx_atom64_dev(ctx, ctx.spill_smem + (u & 0x3FFFFFFFu), op, v1, v2);
}

inline device const BsSurfaceDesc* _ptx_get_surf(_PtxCtx ctx, ulong obj) {
    if (obj == 0ul) return nullptr;
    return (obj < 65536ul) ? &ctx.surfaces[(uint)obj] : (device const BsSurfaceDesc*)obj;
}

inline void _ptx_sust_2d_b32(_PtxCtx ctx, ulong obj, int x_byte, int y, uint val, int bound_mode) {
    device const BsSurfaceDesc* d = _ptx_get_surf(ctx, obj);
    if (!d || d->gpu_va == 0ul) return;
    int w_bytes = (int)(d->width * d->element_bytes);
    int h = (int)d->height;
    if (x_byte < 0 || x_byte + 4 > w_bytes || y < 0 || y >= h) {
        if (bound_mode == 0) return; // trap/ignore out-of-bounds cleanly
        x_byte = clamp(x_byte, 0, max(0, w_bytes - 4));
        y = clamp(y, 0, max(0, h - 1));
    }
    device uchar* ptr = (device uchar*)(d->gpu_va + (ulong)y * (ulong)d->pitch_bytes + (ulong)x_byte);
    _ptx_write_bytes_dev<uint>(ptr, val);
}

inline uint _ptx_suld_2d_b32(_PtxCtx ctx, ulong obj, int x_byte, int y, int bound_mode) {
    device const BsSurfaceDesc* d = _ptx_get_surf(ctx, obj);
    if (!d || d->gpu_va == 0ul) return 0u;
    int w_bytes = (int)(d->width * d->element_bytes);
    int h = (int)d->height;
    if (x_byte < 0 || x_byte + 4 > w_bytes || y < 0 || y >= h) {
        if (bound_mode == 2) return 0u; // zero
        x_byte = clamp(x_byte, 0, max(0, w_bytes - 4));
        y = clamp(y, 0, max(0, h - 1));
    }
    device const uchar* ptr = (device const uchar*)(d->gpu_va + (ulong)y * (ulong)d->pitch_bytes + (ulong)x_byte);
    return _ptx_read_bytes_dev<uint>(ptr);
}
"#;

fn msl_reg_type(ty: PtxType) -> &'static str {
    match ty {
        PtxType::Pred => "bool",
        PtxType::B8 | PtxType::U8 => "uchar",
        PtxType::S8 => "char",
        PtxType::B16 | PtxType::U16 | PtxType::F16 => "ushort",
        PtxType::S16 => "short",
        PtxType::B32 | PtxType::U32 | PtxType::F16x2 => "uint",
        PtxType::S32 => "int",
        PtxType::F32 => "float",
        PtxType::B64 | PtxType::U64 | PtxType::F64 | PtxType::TexRef | PtxType::SurfRef | PtxType::SamplerRef => "ulong",
        PtxType::S64 => "long",
    }
}

fn msl_scalar_mem_type(ty: PtxType) -> &'static str {
    match ty {
        PtxType::Pred | PtxType::B8 | PtxType::U8 => "uchar",
        PtxType::S8 => "char",
        PtxType::B16 | PtxType::U16 | PtxType::F16 => "ushort",
        PtxType::S16 => "short",
        PtxType::B32 | PtxType::U32 | PtxType::F16x2 => "uint",
        PtxType::S32 => "int",
        PtxType::F32 => "float",
        PtxType::B64 | PtxType::U64 | PtxType::TexRef | PtxType::SurfRef | PtxType::SamplerRef => "ulong",
        PtxType::S64 => "long",
        PtxType::F64 => "ulong",
    }
}

#[derive(Clone, Copy)]
enum ParamBacking {
    EntryConst,
    ThreadCallBuf,
    ThreadFnBuf,
    ThreadRet(usize),
}

#[derive(Clone)]
struct VarLayout {
    offset: u32,
    size: u32,
    space: StateSpace,
    ptx_type: PtxType,
    param_backing: Option<ParamBacking>,
}

fn align_up_u32(v: u32, a: u32) -> u32 {
    let a = a.max(1);
    (v + a - 1) & !(a - 1)
}

fn align_up_u64(v: u64, a: u64) -> u64 {
    let a = a.max(1);
    (v + a - 1) & !(a - 1)
}

#[derive(Clone, Copy)]
struct OwnFrameLayout {
    own_local_bytes: u32,
    fn_params_off: u32,
    fn_params_bytes: u32,
    cparams_off: u32,
    cparams_bytes: u32,
    callee_frame_off: u32,
    own_frame_total: u32,
}

struct ModuleLayout {
    data_init: Vec<u8>,
    symbols: Vec<CompiledSymbol>,
    sym_offsets: HashMap<String, (StateSpace, u64)>,
    func_map: HashMap<String, usize>,
    vis_func_indices: HashMap<String, usize>,
    func_call_params: Vec<(HashMap<String, VarLayout>, u32)>,
    func_own_frames: Vec<OwnFrameLayout>,
}

struct FnFrameLayout {
    param_offsets: Vec<(u32, u32)>,
    ret_offsets: Vec<(u32, u32)>,
    param_total_bytes: u32,
    frame_total_bytes: u32,
}

fn compute_fn_frame_layout(f: &FunctionDef) -> FnFrameLayout {
    let mut param_offsets = Vec::with_capacity(f.params.len());
    let mut cur = 0u32;
    for p in &f.params {
        let off = align_up_u32(cur, p.effective_align());
        let sz = p.total_bytes();
        param_offsets.push((off, sz));
        cur = off + sz;
    }
    let param_total_bytes = align_up_u32(cur, 16);

    let mut ret_offsets = Vec::with_capacity(f.ret_params.len());
    let mut rcur = param_total_bytes;
    for rp in &f.ret_params {
        let off = align_up_u32(rcur, rp.effective_align());
        let sz = rp.total_bytes();
        ret_offsets.push((off, sz));
        rcur = off + sz;
    }
    let frame_total_bytes = align_up_u32(rcur, 16).max(16);

    FnFrameLayout {
        param_offsets,
        ret_offsets,
        param_total_bytes,
        frame_total_bytes,
    }
}

fn collect_syms_in_op(op: &Operand, out: &mut HashSet<String>) {
    match op {
        Operand::Symbol(sym, _) => {
            out.insert(sym.clone());
        }
        Operand::Addr { base, .. } | Operand::Neg(base) => collect_syms_in_op(base, out),
        Operand::Pair(a, b) => {
            collect_syms_in_op(a, out);
            collect_syms_in_op(b, out);
        }
        Operand::Vec(v) => {
            for it in v {
                collect_syms_in_op(it, out);
            }
        }
        Operand::TexAddr { obj, coords } => {
            collect_syms_in_op(obj, out);
            for it in coords {
                collect_syms_in_op(it, out);
            }
        }
        _ => {}
    }
}

fn allocate_call_params(func: &FunctionDef) -> (HashMap<String, VarLayout>, u32) {
    let n = func.call_params.len();
    let mut layouts = HashMap::new();
    if n == 0 {
        return (layouts, 0);
    }

    let mut id_map: HashMap<&str, usize> = HashMap::new();
    let mut name_counts: HashMap<&str, usize> = HashMap::new();
    for (i, cp) in func.call_params.iter().enumerate() {
        id_map.insert(cp.msl_id.as_str(), i);
        *name_counts.entry(cp.name.as_str()).or_insert(0) += 1;
    }
    let mut uniq_name_map: HashMap<&str, usize> = HashMap::new();
    for (i, cp) in func.call_params.iter().enumerate() {
        if name_counts.get(cp.name.as_str()) == Some(&1) && !id_map.contains_key(cp.name.as_str()) {
            uniq_name_map.insert(cp.name.as_str(), i);
        }
    }

    let mut first_use = vec![usize::MAX; n];
    let mut last_use = vec![0usize; n];
    let mut label_pos: HashMap<&str, usize> = HashMap::new();
    let mut tmp_syms = HashSet::new();

    for (idx, st) in func.stmts.iter().enumerate() {
        match st {
            Stmt::Label(lbl) => {
                label_pos.insert(lbl.as_str(), idx);
            }
            Stmt::Instr { operands, .. } => {
                tmp_syms.clear();
                for op in operands {
                    collect_syms_in_op(op, &mut tmp_syms);
                }
                for sym in &tmp_syms {
                    if let Some(&ci) = id_map.get(sym.as_str()).or_else(|| uniq_name_map.get(sym.as_str())) {
                        first_use[ci] = first_use[ci].min(idx);
                        last_use[ci] = last_use[ci].max(idx);
                    }
                }
            }
            Stmt::Call { ret_params, arg_params, .. } => {
                for sym in arg_params.iter().chain(ret_params.iter()) {
                    if let Some(&ci) = id_map.get(sym.as_str()).or_else(|| uniq_name_map.get(sym.as_str())) {
                        first_use[ci] = first_use[ci].min(idx);
                        last_use[ci] = last_use[ci].max(idx);
                    }
                }
            }
        }
    }

    let mut back_edges = Vec::new();
    for (bidx, st) in func.stmts.iter().enumerate() {
        if let Stmt::Instr { opcode, operands, .. } = st {
            if opcode == "bra" {
                if let Some(Operand::Symbol(lbl, 0)) = operands.first() {
                    if let Some(&tidx) = label_pos.get(lbl.as_str()) {
                        if tidx <= bidx {
                            back_edges.push((tidx, bidx));
                        }
                    }
                }
            }
        }
    }
    loop {
        let mut changed = false;
        for &(tidx, bidx) in &back_edges {
            for ci in 0..n {
                if first_use[ci] > last_use[ci] {
                    continue;
                }
                if (first_use[ci] < tidx && last_use[ci] >= tidx)
                    || (first_use[ci] <= bidx && last_use[ci] > bidx)
                {
                    let nf = first_use[ci].min(tidx);
                    let nl = last_use[ci].max(bidx);
                    if nf != first_use[ci] || nl != last_use[ci] {
                        first_use[ci] = nf;
                        last_use[ci] = nl;
                        changed = true;
                    }
                }
            }
        }
        if !changed {
            break;
        }
    }

    let mut order: Vec<usize> = (0..n).filter(|&ci| first_use[ci] <= last_use[ci]).collect();
    order.sort_by_key(|&ci| (first_use[ci], last_use[ci], ci));

    // (end_stmt, byte_start, byte_end)
    let mut active: Vec<(usize, u32, u32)> = Vec::new();
    let mut offsets = vec![0u32; n];
    let mut max_end = 0u32;

    for ci in order {
        let cp = &func.call_params[ci];
        let align = cp.effective_align();
        let sz = cp.total_bytes().max(1);
        let f_stmt = first_use[ci];
        let l_stmt = last_use[ci];

        active.retain(|&(end_s, _, _)| end_s >= f_stmt);
        active.sort_by_key(|&(_, s, _)| s);

        let mut cand = 0u32;
        loop {
            cand = align_up_u32(cand, align);
            let cand_end = cand + sz;
            let mut bumped = false;
            for &(_, rs, re) in &active {
                if cand < re && cand_end > rs {
                    cand = re;
                    bumped = true;
                    break;
                }
            }
            if !bumped {
                break;
            }
        }

        offsets[ci] = cand;
        active.push((l_stmt, cand, cand + sz));
        max_end = max_end.max(cand + sz);
    }

    for (ci, cp) in func.call_params.iter().enumerate() {
        let vl = VarLayout {
            offset: offsets[ci],
            size: cp.total_bytes(),
            space: StateSpace::Param,
            ptx_type: cp.ptx_type,
            param_backing: Some(ParamBacking::ThreadCallBuf),
        };
        layouts.insert(cp.msl_id.clone(), vl.clone());
        if uniq_name_map.contains_key(cp.name.as_str()) {
            layouts.insert(cp.name.clone(), vl);
        }
    }

    (layouts, align_up_u32(max_end, 16))
}

fn compute_own_frame_layout(
    module: &PtxModule,
    func_map: &HashMap<String, usize>,
    f: &FunctionDef,
    cp_bytes: u32,
) -> OwnFrameLayout {
    let mut l_off = 0u32;
    for lv in &f.local_vars {
        let align = lv.effective_align();
        let sz = lv.total_bytes();
        l_off = align_up_u32(l_off, align) + sz;
    }
    let own_local_bytes = align_up_u32(l_off, 16);
    let fn_params_off = own_local_bytes;
    let fn_params_bytes = if f.is_entry {
        0
    } else {
        compute_fn_frame_layout(f).param_total_bytes
    };
    let cparams_off = fn_params_off + fn_params_bytes;
    let cparams_bytes = align_up_u32(cp_bytes, 16);
    let callee_frame_off = cparams_off + cparams_bytes;

    let mut max_callee_frame_bytes = 0u32;
    for s in &f.stmts {
        if let Stmt::Call { callee, .. } = s {
            if callee == "vprintf" {
                continue;
            }
            if let Some(&idx) = func_map.get(callee) {
                let target_fn = &module.functions[idx];
                if target_fn.has_body {
                    let fl = compute_fn_frame_layout(target_fn);
                    max_callee_frame_bytes = max_callee_frame_bytes.max(fl.frame_total_bytes);
                }
            }
        }
    }

    let own_frame_total = align_up_u32(callee_frame_off + max_callee_frame_bytes, 16);
    OwnFrameLayout {
        own_local_bytes,
        fn_params_off,
        fn_params_bytes,
        cparams_off,
        cparams_bytes,
        callee_frame_off,
        own_frame_total,
    }
}

fn emit_dev_copy(dst: &str, src: &str, bytes: u32, out: &mut String) {
    match bytes {
        0 => {}
        1 => {
            let _ = write!(out, "_ptx_write_bytes_dev<uchar>({dst}, _ptx_read_bytes_dev<uchar>({src})); ");
        }
        2 => {
            let _ = write!(out, "_ptx_write_bytes_dev<ushort>({dst}, _ptx_read_bytes_dev<ushort>({src})); ");
        }
        4 => {
            let _ = write!(out, "_ptx_write_bytes_dev<uint>({dst}, _ptx_read_bytes_dev<uint>({src})); ");
        }
        8 => {
            let _ = write!(out, "_ptx_write_bytes_dev<ulong>({dst}, _ptx_read_bytes_dev<ulong>({src})); ");
        }
        12 => {
            let _ = write!(
                out,
                "_ptx_write_bytes_dev<ulong>({dst}, _ptx_read_bytes_dev<ulong>({src})); _ptx_write_bytes_dev<uint>({dst} + 8u, _ptx_read_bytes_dev<uint>({src} + 8u)); "
            );
        }
        16 => {
            let _ = write!(
                out,
                "_ptx_write_bytes_dev<ulong>({dst}, _ptx_read_bytes_dev<ulong>({src})); _ptx_write_bytes_dev<ulong>({dst} + 8u, _ptx_read_bytes_dev<ulong>({src} + 8u)); "
            );
        }
        n => {
            let _ = write!(out, "for (uint _i = 0u; _i < {n}u; ++_i) ({dst})[_i] = ({src})[_i]; ");
        }
    }
}

fn build_module_layout(module: &PtxModule) -> ModuleLayout {
    let mut data_init = Vec::new();
    let mut symbols = Vec::new();
    let mut sym_offsets = HashMap::new();

    for (space_id, list) in [(1u32, &module.consts), (0u32, &module.globals)] {
        for v in list {
            let align = v.effective_align() as u64;
            let sz = v.total_bytes() as u64;
            let off = align_up_u64(data_init.len() as u64, align);
            data_init.resize(off as usize, 0);
            if !v.init_bytes.is_empty() {
                let copy_len = v.init_bytes.len().min(sz as usize);
                data_init.extend_from_slice(&v.init_bytes[..copy_len]);
            }
            let target_len = (off + sz) as usize;
            if data_init.len() < target_len {
                data_init.resize(target_len, 0);
            }
            sym_offsets.insert(v.name.clone(), (v.space, off));
            symbols.push(CompiledSymbol {
                name: v.name.clone(),
                offset: off,
                size_bytes: sz,
                space: space_id,
            });
        }
    }

    let final_len = align_up_u64(data_init.len() as u64, 16) as usize;
    if final_len > 0 {
        data_init.resize(final_len, 0);
    }

    let mut func_map = HashMap::new();
    let mut vis_func_indices = HashMap::new();
    let mut vis_idx = 0usize;
    for (idx, f) in module.functions.iter().enumerate() {
        func_map.insert(f.name.clone(), idx);
        if !f.is_entry && f.has_body {
            vis_func_indices.insert(f.name.clone(), vis_idx);
            vis_idx += 1;
        }
    }

    let mut func_call_params = Vec::with_capacity(module.functions.len());
    let mut func_own_frames = Vec::with_capacity(module.functions.len());
    for f in &module.functions {
        let (cp_layouts, cp_bytes) = allocate_call_params(f);
        let own_frame = compute_own_frame_layout(module, &func_map, f, cp_bytes);
        func_call_params.push((cp_layouts, cp_bytes));
        func_own_frames.push(own_frame);
    }

    ModuleLayout {
        data_init,
        symbols,
        sym_offsets,
        func_map,
        vis_func_indices,
        func_call_params,
        func_own_frames,
    }
}

#[derive(Clone, Copy, Default)]
struct AuxUsageFlags {
    uses_bar_red: bool,
    uses_smem_lock: bool,
    uses_dyn_shared: bool,
}

fn compute_func_aux_flags(
    module: &PtxModule,
    func_map: &HashMap<String, usize>,
    extern_syms: &HashSet<String>,
    func: &FunctionDef,
    visiting: &mut HashSet<String>,
) -> AuxUsageFlags {
    let mut flags = AuxUsageFlags::default();
    for s in &func.stmts {
        match s {
            Stmt::Call { callee, .. } => {
                if let Some(&idx) = func_map.get(callee) {
                    if visiting.insert(callee.clone()) {
                        let sub = compute_func_aux_flags(module, func_map, extern_syms, &module.functions[idx], visiting);
                        flags.uses_bar_red |= sub.uses_bar_red;
                        flags.uses_smem_lock |= sub.uses_smem_lock;
                        flags.uses_dyn_shared |= sub.uses_dyn_shared;
                        visiting.remove(callee);
                    }
                }
            }
            Stmt::Instr { opcode, mods, operands, .. } => {
                if (opcode == "bar" || opcode == "barrier") && mods.iter().any(|m| m == "red") {
                    flags.uses_bar_red = true;
                }
                if opcode == "atom" || opcode == "red" {
                    if let Some(ty) = find_last_type(mods) {
                        if ty.size_bytes() == 8 {
                            let sp = find_space(mods);
                            if sp == Some(StateSpace::Shared) || sp.is_none() {
                                flags.uses_smem_lock = true;
                            }
                        }
                    }
                }
                for op in operands {
                    check_extern_sym_in_op(op, extern_syms, &mut flags.uses_dyn_shared);
                }
            }
            Stmt::Label(_) => {}
        }
    }
    flags
}

fn check_extern_sym_in_op(op: &Operand, extern_syms: &HashSet<String>, found: &mut bool) {
    if *found { return; }
    match op {
        Operand::Symbol(s, _) => {
            if extern_syms.contains(s) { *found = true; }
        }
        Operand::Addr { base, .. } => check_extern_sym_in_op(base, extern_syms, found),
        Operand::Neg(inner) => check_extern_sym_in_op(inner, extern_syms, found),
        Operand::Pair(a, b) => {
            check_extern_sym_in_op(a, extern_syms, found);
            check_extern_sym_in_op(b, extern_syms, found);
        }
        Operand::Vec(v) => {
            for it in v { check_extern_sym_in_op(it, extern_syms, found); }
        }
        Operand::TexAddr { obj, coords } => {
            check_extern_sym_in_op(obj, extern_syms, found);
            for it in coords { check_extern_sym_in_op(it, extern_syms, found); }
        }
        _ => {}
    }
}

struct FuncEmitCtx<'a> {
    module: &'a PtxModule,
    mod_layout: &'a ModuleLayout,
    func: &'a FunctionDef,
    reg_types: HashMap<String, PtxType>,
    reg_msl: HashMap<String, String>,
    param_layouts: HashMap<String, VarLayout>,
    local_layouts: HashMap<String, VarLayout>,
    shared_layouts: HashMap<String, VarLayout>,
    call_param_layouts: HashMap<String, VarLayout>,
    cparam_total_bytes: u32,
    own_frame: OwnFrameLayout,
    total_local_bytes: u32,
    total_static_shared_bytes: u32,
    spilled_shared_bytes: u32,
    spilled_smem: bool,
    uses_dyn_shared: bool,
    uses_bar_red: bool,
    uses_smem_lock: bool,
    uses_surfaces: bool,
    uses_locks: bool,
}

impl<'a> FuncEmitCtx<'a> {
    fn new(
        module: &'a PtxModule,
        mod_layout: &'a ModuleLayout,
        func: &'a FunctionDef,
        aux_flags: AuxUsageFlags,
    ) -> Result<(Self, Vec<CompiledParam>, u32), String> {
        let mut reg_types = HashMap::new();
        let mut reg_msl = HashMap::new();
        for r in &func.regs {
            reg_types.insert(r.name.clone(), r.ptx_type);
            reg_msl.insert(r.name.clone(), r.msl_name.clone());
        }

        let mut param_layouts = HashMap::new();
        let mut compiled_params = Vec::new();
        let mut p_off = 0u32;
        for p in &func.params {
            let align = p.effective_align();
            let sz = p.total_bytes();
            p_off = align_up_u32(p_off, align);
            let backing = if func.is_entry { ParamBacking::EntryConst } else { ParamBacking::ThreadFnBuf };
            param_layouts.insert(
                p.name.clone(),
                VarLayout { offset: p_off, size: sz, space: StateSpace::Param, ptx_type: p.ptx_type, param_backing: Some(backing) },
            );
            compiled_params.push(CompiledParam {
                offset: p_off,
                size_bytes: sz,
                align_bytes: align,
                is_pointer: p.array_len.is_none() && p.ptx_type == PtxType::U64,
            });
            p_off += sz;
        }
        // Return params for `.func`
        for (ri, rp) in func.ret_params.iter().enumerate() {
            let sz = rp.total_bytes();
            param_layouts.insert(
                rp.name.clone(),
                VarLayout { offset: 0, size: sz, space: StateSpace::Param, ptx_type: rp.ptx_type, param_backing: Some(ParamBacking::ThreadRet(ri)) },
            );
        }
        let param_total_bytes = if func.is_entry && p_off > 0 { align_up_u32(p_off, 16) } else { p_off };

        let mut local_layouts = HashMap::new();
        let mut l_off = 0u32;
        for lv in &func.local_vars {
            let align = lv.effective_align();
            let sz = lv.total_bytes();
            l_off = align_up_u32(l_off, align);
            local_layouts.insert(
                lv.msl_id.clone(),
                VarLayout { offset: l_off, size: sz, space: StateSpace::Local, ptx_type: lv.ptx_type, param_backing: None },
            );
            local_layouts.insert(
                lv.name.clone(),
                VarLayout { offset: l_off, size: sz, space: StateSpace::Local, ptx_type: lv.ptx_type, param_backing: None },
            );
            l_off += sz;
        }
        let total_local_bytes = align_up_u32(l_off, 16);

        let mut shared_layouts = HashMap::new();
        let mut s_off = 0u32;
        for sv in &func.shared_vars {
            let align = sv.effective_align();
            let sz = sv.total_bytes();
            s_off = align_up_u32(s_off, align);
            shared_layouts.insert(
                sv.msl_id.clone(),
                VarLayout { offset: s_off, size: sz, space: StateSpace::Shared, ptx_type: sv.ptx_type, param_backing: None },
            );
            shared_layouts.insert(
                sv.name.clone(),
                VarLayout { offset: s_off, size: sz, space: StateSpace::Shared, ptx_type: sv.ptx_type, param_backing: None },
            );
            s_off += sz;
        }
        for sv in &module.module_shared {
            let align = sv.effective_align();
            let sz = sv.total_bytes();
            s_off = align_up_u32(s_off, align);
            shared_layouts.insert(
                sv.name.clone(),
                VarLayout { offset: s_off, size: sz, space: StateSpace::Shared, ptx_type: sv.ptx_type, param_backing: None },
            );
            s_off += sz;
        }
        let total_static_shared_bytes = align_up_u32(s_off, 16);
        let aux_tg_bytes = (if aux_flags.uses_bar_red { 4u32 } else { 0u32 })
            + (if aux_flags.uses_smem_lock { 4u32 } else { 0u32 });
        let spilled_smem = func.is_entry
            && total_static_shared_bytes > 0
            && (total_static_shared_bytes + aux_tg_bytes > MAX_STATIC_SHARED_BYTES);
        let spilled_shared_bytes = if spilled_smem { total_static_shared_bytes } else { 0 };
        if spilled_smem {
            for vl in shared_layouts.values_mut() {
                if vl.offset < 0x8000_0000 {
                    vl.offset |= 0x4000_0000;
                }
            }
        }

        let dyn_off = 0x8000_0000u32;
        for es in &module.extern_shared {
            shared_layouts.insert(
                es.name.clone(),
                VarLayout { offset: dyn_off, size: 0, space: StateSpace::Shared, ptx_type: es.ptx_type, param_backing: None },
            );
        }

        let fidx = mod_layout.func_map[&func.name];
        let (call_param_layouts, cparam_total_bytes) = mod_layout.func_call_params[fidx].clone();
        let own_frame = mod_layout.func_own_frames[fidx];

        let ctx = Self {
            module,
            mod_layout,
            func,
            reg_types,
            reg_msl,
            param_layouts,
            local_layouts,
            shared_layouts,
            call_param_layouts,
            cparam_total_bytes,
            own_frame,
            total_local_bytes,
            total_static_shared_bytes,
            spilled_shared_bytes,
            spilled_smem,
            uses_dyn_shared: aux_flags.uses_dyn_shared,
            uses_bar_red: aux_flags.uses_bar_red,
            uses_smem_lock: aux_flags.uses_smem_lock,
            uses_surfaces: false,
            uses_locks: false,
        };
        Ok((ctx, compiled_params, param_total_bytes))
    }

    fn reg_var(&self, name: &str) -> Result<(&str, PtxType), String> {
        let msl = self.reg_msl.get(name).ok_or_else(|| format!("undeclared register {name}"))?;
        let ty = *self.reg_types.get(name).ok_or_else(|| format!("undeclared register {name}"))?;
        Ok((msl.as_str(), ty))
    }

    fn special_expr(&self, sr: &SpecialReg) -> &'static str {
        match sr {
            SpecialReg::Tid(0) => "_ptx_ctx.tid.x",
            SpecialReg::Tid(1) => "_ptx_ctx.tid.y",
            SpecialReg::Tid(2) => "_ptx_ctx.tid.z",
            SpecialReg::Ntid(0) => "_ptx_ctx.ntid.x",
            SpecialReg::Ntid(1) => "_ptx_ctx.ntid.y",
            SpecialReg::Ntid(2) => "_ptx_ctx.ntid.z",
            SpecialReg::Ctaid(0) => "_ptx_ctx.ctaid.x",
            SpecialReg::Ctaid(1) => "_ptx_ctx.ctaid.y",
            SpecialReg::Ctaid(2) => "_ptx_ctx.ctaid.z",
            SpecialReg::Nctaid(0) => "_ptx_ctx.nctaid.x",
            SpecialReg::Nctaid(1) => "_ptx_ctx.nctaid.y",
            SpecialReg::Nctaid(2) => "_ptx_ctx.nctaid.z",
            SpecialReg::LaneId => "_ptx_ctx.laneid",
            SpecialReg::WarpId => "_ptx_ctx.warpid",
            SpecialReg::WarpSz => "32u",
            SpecialReg::LaneMaskEq => "(1u << _ptx_ctx.laneid)",
            SpecialReg::LaneMaskLt => "((_ptx_ctx.laneid == 0u) ? 0u : ((1u << _ptx_ctx.laneid) - 1u))",
            SpecialReg::LaneMaskLe => "((_ptx_ctx.laneid == 31u) ? 0xFFFFFFFFu : ((2u << _ptx_ctx.laneid) - 1u))",
            SpecialReg::LaneMaskGt => "((_ptx_ctx.laneid == 31u) ? 0u : (~((2u << _ptx_ctx.laneid) - 1u)))",
            SpecialReg::LaneMaskGe => "((_ptx_ctx.laneid == 0u) ? 0xFFFFFFFFu : (~((1u << _ptx_ctx.laneid) - 1u)))",
            SpecialReg::Clock => "_ptx_clock_ctr++",
            SpecialReg::Clock64 | SpecialReg::GlobalTimer => "((ulong)(_ptx_clock_ctr++))",
            SpecialReg::Tid(_) | SpecialReg::Ntid(_) | SpecialReg::Ctaid(_) | SpecialReg::Nctaid(_) => "0u",
        }
    }

    fn symbol_addr_expr(&mut self, name: &str, off: i64) -> Result<(StateSpace, String), String> {
        if let Some(vl) = self.shared_layouts.get(name) {
            if vl.offset >= 0x8000_0000 {
                self.uses_dyn_shared = true;
            }
            let addr = (vl.offset as i64 + off) as u64;
            return Ok((StateSpace::Shared, format!("{addr}ul")));
        }
        if let Some(vl) = self.local_layouts.get(name) {
            let rel = (vl.offset as i64 + off) as u64;
            return Ok((StateSpace::Local, format!("((ulong)_ptx_ctx.lmem_base + {rel}ul)")));
        }
        if let Some(vl) = self.param_layouts.get(name) {
            let addr = (vl.offset as i64 + off) as u64;
            return Ok((StateSpace::Param, format!("{addr}ul")));
        }
        if let Some(vl) = self.call_param_layouts.get(name) {
            let addr = (vl.offset as i64 + off) as u64;
            return Ok((StateSpace::Param, format!("{addr}ul")));
        }
        if let Some((sp, base_off)) = self.mod_layout.sym_offsets.get(name) {
            let addr = (*base_off as i64 + off) as u64;
            return Ok((*sp, format!("((ulong)_ptx_ctx.consts + {addr}ul)")));
        }
        Err(format!("unresolved symbol '{name}'"))
    }

    fn read_as(&mut self, op: &Operand, expected_ty: PtxType) -> Result<String, String> {
        match op {
            Operand::Reg(r) => {
                let (msl, rty) = self.reg_var(r)?;
                Ok(cast_reg_val(msl, rty, expected_ty))
            }
            Operand::Special(sr) => {
                let e = self.special_expr(sr);
                Ok(cast_expr_from_u32_or_u64(e, matches!(sr, SpecialReg::Clock64 | SpecialReg::GlobalTimer), expected_ty))
            }
            Operand::ImmInt(v) => Ok(format_int_lit(*v, expected_ty)),
            Operand::ImmF32Bits(b) => {
                if expected_ty == PtxType::F32 {
                    Ok(format!("as_type<float>(0x{b:08X}u)"))
                } else if expected_ty == PtxType::F64 {
                    let f = f32::from_bits(*b) as f64;
                    Ok(format!("0x{:016X}ul", f.to_bits()))
                } else {
                    Ok(format!("0x{b:08X}u"))
                }
            }
            Operand::ImmF64Bits(b) => Ok(format!("0x{b:016X}ul")),
            Operand::ImmF64(f) => {
                if expected_ty == PtxType::F32 {
                    Ok(format!("as_type<float>(0x{:08X}u)", (*f as f32).to_bits()))
                } else if expected_ty == PtxType::F64 {
                    Ok(format!("0x{:016X}ul", f.to_bits()))
                } else {
                    Ok(format_int_lit(*f as i128, expected_ty))
                }
            }
            Operand::Symbol(sym, off) => {
                let (_sp, expr) = self.symbol_addr_expr(sym, *off)?;
                Ok(cast_expr_from_u32_or_u64(&expr, true, expected_ty))
            }
            Operand::Neg(inner) => {
                let inner_e = self.read_as(inner, expected_ty)?;
                if expected_ty == PtxType::Pred {
                    Ok(format!("(!({inner_e}))"))
                } else {
                    Ok(format!("(-({inner_e}))"))
                }
            }
            other => Err(format!("cannot read operand {other:?} as scalar {expected_ty:?}")),
        }
    }

    fn assign_to(&mut self, dst: &Operand, expr: &str, src_ty: PtxType) -> Result<String, String> {
        match dst {
            Operand::Sink => Ok(format!("(void)({expr});")),
            Operand::Reg(r) => {
                let (msl, rty) = self.reg_var(r)?;
                let msl = msl.to_string();
                let rhs = cast_expr_between(expr, src_ty, rty);
                Ok(format!("{msl} = {rhs};"))
            }
            other => Err(format!("invalid scalar destination {other:?}")),
        }
    }

    fn emit_scope_decls(
        &self,
        scope_id: usize,
        local_scopes: &HashMap<usize, HashSet<String>>,
        out: &mut String,
        indent: &str,
    ) {
        if let Some(local_set) = local_scopes.get(&scope_id) {
            for r in &self.func.regs {
                if local_set.contains(&r.name) {
                    let rt = msl_reg_type(r.ptx_type);
                    let init = if r.ptx_type == PtxType::Pred { "false" } else { "0" };
                    let _ = writeln!(out, "{indent}{rt} {} = {init};", r.msl_name);
                }
            }
        }
    }

    fn emit_nodes(
        &mut self,
        nodes: &[Node],
        local_scopes: &HashMap<usize, HashSet<String>>,
        out: &mut String,
        indent: &str,
    ) -> Result<(), String> {
        for n in nodes {
            match n {
                Node::Stmt(s) => self.emit_instr(s, out, indent)?,
                Node::Return => {
                    let _ = writeln!(out, "{indent}return;");
                }
                Node::Break => {
                    let _ = writeln!(out, "{indent}break;");
                }
                Node::Continue => {
                    let _ = writeln!(out, "{indent}continue;");
                }
                Node::SetBb(t) => {
                    let _ = writeln!(out, "{indent}_bb = {t}u;");
                }
                Node::If { pred_reg, negated, then_body } => {
                    let (msl, _) = self.reg_var(pred_reg)?;
                    let cond = if *negated { format!("(!{msl})") } else { msl.to_string() };
                    let _ = writeln!(out, "{indent}if ({cond}) {{");
                    let inner_indent = format!("{indent}    ");
                    self.emit_nodes(then_body, local_scopes, out, &inner_indent)?;
                    let _ = writeln!(out, "{indent}}}");
                }
                Node::IfElse { pred_reg, negated, then_body, else_body } => {
                    let (msl, _) = self.reg_var(pred_reg)?;
                    let cond = if *negated { format!("(!{msl})") } else { msl.to_string() };
                    if then_body.len() == 1 && else_body.len() == 1 {
                        if let (Node::SetBb(t), Node::SetBb(f)) = (&then_body[0], &else_body[0]) {
                            let _ = writeln!(out, "{indent}_bb = ({cond}) ? {t}u : {f}u;");
                            continue;
                        }
                    }
                    let _ = writeln!(out, "{indent}if ({cond}) {{");
                    let inner_indent = format!("{indent}    ");
                    self.emit_nodes(then_body, local_scopes, out, &inner_indent)?;
                    let _ = writeln!(out, "{indent}}} else {{");
                    self.emit_nodes(else_body, local_scopes, out, &inner_indent)?;
                    let _ = writeln!(out, "{indent}}}");
                }
                Node::DoWhile { body, pred_reg, negated } => {
                    let _ = writeln!(out, "{indent}while (true) {{");
                    let inner_indent = format!("{indent}    ");
                    self.emit_nodes(body, local_scopes, out, &inner_indent)?;
                    let (msl, _) = self.reg_var(pred_reg)?;
                    let cond = if *negated { format!("(!{msl})") } else { msl.to_string() };
                    let _ = writeln!(out, "{indent}    if (!({cond})) break;");
                    let _ = writeln!(out, "{indent}}}");
                }
                Node::Loop { body } => {
                    let _ = writeln!(out, "{indent}while (true) {{");
                    let inner_indent = format!("{indent}    ");
                    self.emit_nodes(body, local_scopes, out, &inner_indent)?;
                    let _ = writeln!(out, "{indent}}}");
                }
                Node::IfBb { scope_id, targets, always_run, body } => {
                    if *always_run {
                        let has_decls = local_scopes.contains_key(scope_id);
                        if has_decls {
                            let _ = writeln!(out, "{indent}{{");
                            let inner_indent = format!("{indent}    ");
                            self.emit_scope_decls(*scope_id, local_scopes, out, &inner_indent);
                            self.emit_nodes(body, local_scopes, out, &inner_indent)?;
                            let _ = writeln!(out, "{indent}}}");
                        } else {
                            self.emit_nodes(body, local_scopes, out, indent)?;
                        }
                    } else {
                        let cond = targets
                            .iter()
                            .map(|t| format!("_bb == {t}u"))
                            .collect::<Vec<_>>()
                            .join(" || ");
                        let _ = writeln!(out, "{indent}if ({cond}) {{");
                        let inner_indent = format!("{indent}    ");
                        self.emit_scope_decls(*scope_id, local_scopes, out, &inner_indent);
                        self.emit_nodes(body, local_scopes, out, &inner_indent)?;
                        let _ = writeln!(out, "{indent}}}");
                    }
                }
                Node::SwitchLoop { blocks, block_ids, .. } => {
                    let _ = writeln!(out, "{indent}{{");
                    let _ = writeln!(out, "{indent}    bool _in_scc = true;");
                    let _ = writeln!(out, "{indent}    while (_in_scc) {{");
                    let _ = writeln!(out, "{indent}        switch (_bb) {{");
                    let inner_indent = format!("{indent}                ");
                    for bb in blocks {
                        let _ = writeln!(out, "{indent}            case {}u: {{", bb.id);
                        self.emit_nodes(&bb.body, local_scopes, out, &inner_indent)?;
                        match &bb.term {
                            TermKind::Return => {
                                let _ = writeln!(out, "{inner_indent}return;");
                            }
                            TermKind::Branch(t) => {
                                if block_ids.contains(t) {
                                    let _ = writeln!(out, "{inner_indent}_bb = {t}u; break;");
                                } else {
                                    let _ = writeln!(out, "{inner_indent}_bb = {t}u; _in_scc = false; break;");
                                }
                            }
                            TermKind::CondBranch { pred_reg, negated, t_target, f_target } => {
                                let (msl, _) = self.reg_var(pred_reg)?;
                                let cond = if *negated { format!("(!{msl})") } else { msl.to_string() };
                                let t_in = block_ids.contains(t_target);
                                let f_in = block_ids.contains(f_target);
                                if t_in && f_in {
                                    let _ = writeln!(out, "{inner_indent}_bb = ({cond}) ? {t_target}u : {f_target}u; break;");
                                } else {
                                    let _ = writeln!(out, "{inner_indent}if ({cond}) {{");
                                    if t_in {
                                        let _ = writeln!(out, "{inner_indent}    _bb = {t_target}u; break;");
                                    } else {
                                        let _ = writeln!(out, "{inner_indent}    _bb = {t_target}u; _in_scc = false; break;");
                                    }
                                    let _ = writeln!(out, "{inner_indent}}} else {{");
                                    if f_in {
                                        let _ = writeln!(out, "{inner_indent}    _bb = {f_target}u; break;");
                                    } else {
                                        let _ = writeln!(out, "{inner_indent}    _bb = {f_target}u; _in_scc = false; break;");
                                    }
                                    let _ = writeln!(out, "{inner_indent}}}");
                                }
                            }
                        }
                        let _ = writeln!(out, "{indent}            }}");
                    }
                    let _ = writeln!(out, "{indent}            default: _in_scc = false; break;");
                    let _ = writeln!(out, "{indent}        }}");
                    let _ = writeln!(out, "{indent}    }}");
                    let _ = writeln!(out, "{indent}}}");
                }
            }
        }
        Ok(())
    }

    fn emit_instr(&mut self, stmt: &Stmt, out: &mut String, indent: &str) -> Result<(), String> {
        match stmt {
            Stmt::Label(_) => Ok(()),
            Stmt::Call { line, guard, ret_params, callee, arg_params, .. } => {
                if callee == "vprintf" {
                    // Emit zero into retval if present; diagnostic print stub is safe no-op
                    if let Some(ret0) = ret_params.first() {
                        if let Some(rl) = self.call_param_layouts.get(ret0) {
                            let off = rl.offset;
                            let _ = writeln!(out, "{indent}_ptx_write_bytes_dev<uint>(_cparams + {off}u, 0u);");
                        }
                    }
                    return Ok(());
                }
                let Some(&fidx) = self.mod_layout.func_map.get(callee) else {
                    return Err(format!("line {line}: call to undefined .func '{callee}'"));
                };
                let target_fn = &self.module.functions[fidx];
                if !target_fn.has_body {
                    return Err(format!("line {line}: call to extern .func '{callee}' with no body"));
                }
                let Some(&vft_idx) = self.mod_layout.vis_func_indices.get(callee) else {
                    return Err(format!("line {line}: missing VFT index for .func '{callee}'"));
                };
                let fn_msl = format!("_fn_{}", sanitize_ident(callee));
                let frame_layout = compute_fn_frame_layout(target_fn);

                let mut copy_in = String::new();
                for (i, ap) in arg_params.iter().enumerate() {
                    let vl = self
                        .call_param_layouts
                        .get(ap)
                        .ok_or_else(|| format!("line {line}: unknown call arg param '{ap}'"))?;
                    if let Some(&(p_off, p_sz)) = frame_layout.param_offsets.get(i) {
                        let csz = vl.size.min(p_sz);
                        emit_dev_copy(
                            &format!("(_cframe + {p_off}u)"),
                            &format!("(_cparams + {}u)", vl.offset),
                            csz,
                            &mut copy_in,
                        );
                    }
                }

                let mut copy_out = String::new();
                for (j, rp) in ret_params.iter().enumerate() {
                    let vl = self
                        .call_param_layouts
                        .get(rp)
                        .ok_or_else(|| format!("line {line}: unknown call ret param '{rp}'"))?;
                    if let Some(&(r_off, r_sz)) = frame_layout.ret_offsets.get(j) {
                        let csz = vl.size.min(r_sz);
                        emit_dev_copy(
                            &format!("(_cparams + {}u)", vl.offset),
                            &format!("(_cframe + {r_off}u)"),
                            csz,
                            &mut copy_out,
                        );
                    }
                }

                let call_stmt = format!(
                    "{{ /* BS_CALL_REF: {fn_msl} */ device uchar* _cframe = _ptx_ctx.lmem + _ptx_ctx.lmem_base + {}u; {copy_in}uint _saved_lb = _ptx_ctx.lmem_base; _ptx_ctx.lmem_base = _saved_lb + {}u; _ptx_ctx.vft[{vft_idx}](_ptx_ctx, _cframe); _ptx_ctx.lmem_base = _saved_lb; {copy_out}}}",
                    self.own_frame.callee_frame_off,
                    self.own_frame.own_frame_total
                );
                if let Some(g) = guard {
                    let gcond = self.guard_expr(g)?;
                    let _ = writeln!(out, "{indent}if ({gcond}) {call_stmt}");
                } else {
                    let _ = writeln!(out, "{indent}{call_stmt}");
                }
                Ok(())
            }
            Stmt::Instr { line, guard, opcode, mods, operands } => {
                let mut body = String::new();
                self.emit_instr_inner(*line, opcode, mods, operands, &mut body)?;
                if let Some(g) = guard {
                    let gcond = self.guard_expr(g)?;
                    let _ = writeln!(out, "{indent}if ({gcond}) {{ {body} }}");
                } else {
                    let _ = writeln!(out, "{indent}{body}");
                }
                Ok(())
            }
        }
    }

    fn guard_expr(&self, g: &Guard) -> Result<String, String> {
        let (msl, _) = self.reg_var(&g.pred_reg)?;
        if g.negated {
            Ok(format!("(!{msl})"))
        } else {
            Ok(msl.to_string())
        }
    }

    fn emit_instr_inner(
        &mut self,
        line: usize,
        opcode: &str,
        mods: &[String],
        operands: &[Operand],
        out: &mut String,
    ) -> Result<(), String> {
        let ty = find_last_type(mods);
        match opcode {
            "ret" | "exit" => {
                out.push_str("return;");
                Ok(())
            }
            "bra" => {
                let target = match operands.first() {
                    Some(Operand::ImmInt(id)) => *id as usize,
                    other => return Err(format!("line {line}: bad bra operand {other:?}")),
                };
                let _ = write!(out, "_bb = {target}u; break;");
                Ok(())
            }
            "bar" | "barrier" => {
                if mods.first().map(|s| s.as_str()) == Some("warp") {
                    out.push_str("simdgroup_barrier(mem_flags::mem_none);");
                    return Ok(());
                }
                if mods.first().map(|s| s.as_str()) == Some("red") {
                    self.uses_bar_red = true;
                    let op_code = match mods.get(1).map(|s| s.as_str()) {
                        Some("and") => 0,
                        Some("or") => 1,
                        Some("popc") => 2,
                        other => return Err(format!("line {line}: unsupported bar.red op {other:?}")),
                    };
                    let pred_op = operands.get(2).ok_or_else(|| format!("line {line}: bar.red missing pred"))?;
                    let p_expr = self.read_as(pred_op, PtxType::Pred)?;
                    let r_expr = format!("_ptx_bar_red(_ptx_ctx, _ptx_ctx.lid, {p_expr}, {op_code})");
                    let res_ty = if op_code == 2 { PtxType::U32 } else { PtxType::Pred };
                    let assign = self.assign_to(&operands[0], &r_expr, res_ty)?;
                    out.push_str(&assign);
                    return Ok(());
                }
                if self.spilled_smem {
                    out.push_str("threadgroup_barrier(mem_flags::mem_device_and_threadgroup);");
                } else {
                    out.push_str("threadgroup_barrier(mem_flags::mem_threadgroup);");
                }
                Ok(())
            }
            "membar" | "fence" => {
                if mods.iter().any(|m| m == "cta") {
                    if self.spilled_smem {
                        out.push_str("atomic_thread_fence(mem_flags::mem_device_and_threadgroup, memory_order_seq_cst, thread_scope_threadgroup);");
                    } else {
                        out.push_str("atomic_thread_fence(mem_flags::mem_threadgroup, memory_order_seq_cst, thread_scope_threadgroup);");
                    }
                } else {
                    out.push_str("atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);");
                }
                Ok(())
            }
            "nanosleep" => {
                out.push_str("atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);");
                Ok(())
            }
            "mov" => {
                let ty = ty.ok_or_else(|| format!("line {line}: mov missing type"))?;
                if operands.len() != 2 {
                    return Err(format!("line {line}: mov expects 2 operands"));
                }
                match (&operands[0], &operands[1]) {
                    (Operand::Vec(dsts), Operand::Reg(_)) if dsts.len() == 2 => {
                        let s = self.read_as(&operands[1], PtxType::U64)?;
                        if ty.size_bytes() == 8 {
                            let s0 = self.assign_to(&dsts[0], &format!("((uint)({s}))"), PtxType::U32)?;
                            let s1 = self.assign_to(&dsts[1], &format!("((uint)(({s}) >> 32))"), PtxType::U32)?;
                            let _ = write!(out, "{s0} {s1}");
                        } else {
                            let s32 = self.read_as(&operands[1], PtxType::U32)?;
                            let s0 = self.assign_to(&dsts[0], &format!("((ushort)({s32}))"), PtxType::U16)?;
                            let s1 = self.assign_to(&dsts[1], &format!("((ushort)(({s32}) >> 16))"), PtxType::U16)?;
                            let _ = write!(out, "{s0} {s1}");
                        }
                        Ok(())
                    }
                    (dst, Operand::Vec(srcs)) if srcs.len() == 2 => {
                        if ty.size_bytes() == 8 {
                            let lo = self.read_as(&srcs[0], PtxType::U32)?;
                            let hi = self.read_as(&srcs[1], PtxType::U32)?;
                            let expr = format!("(((ulong){lo}) | (((ulong){hi}) << 32))");
                            let a = self.assign_to(dst, &expr, PtxType::U64)?;
                            out.push_str(&a);
                        } else {
                            let lo = self.read_as(&srcs[0], PtxType::U16)?;
                            let hi = self.read_as(&srcs[1], PtxType::U16)?;
                            let expr = format!("(((uint){lo}) | (((uint){hi}) << 16))");
                            let a = self.assign_to(dst, &expr, PtxType::U32)?;
                            out.push_str(&a);
                        }
                        Ok(())
                    }
                    _ => {
                        let src = self.read_as(&operands[1], ty)?;
                        let a = self.assign_to(&operands[0], &src, ty)?;
                        out.push_str(&a);
                        Ok(())
                    }
                }
            }
            "cvta" => {
                let to_gen = mods.iter().any(|m| m == "to");
                let space = if mods.iter().any(|m| m == "shared") {
                    StateSpace::Shared
                } else if mods.iter().any(|m| m == "local") {
                    StateSpace::Local
                } else if mods.iter().any(|m| m == "const") {
                    StateSpace::Const
                } else if mods.iter().any(|m| m == "global") {
                    StateSpace::Global
                } else {
                    return Err(format!("line {line}: cvta missing space"));
                };
                let src_e = match &operands[1] {
                    Operand::Symbol(sym, off) => {
                        let (_sp, e) = self.symbol_addr_expr(sym, *off)?;
                        e
                    }
                    other => self.read_as(other, PtxType::U64)?,
                };
                let expr = if to_gen {
                    let tag = match space {
                        StateSpace::Global => 0u64,
                        StateSpace::Shared => 1u64,
                        StateSpace::Local => 2u64,
                        StateSpace::Const => 3u64,
                        _ => 0u64,
                    };
                    if tag == 0 {
                        format!("(({src_e}) & ~_BS_PTR_TAG_MASK)")
                    } else {
                        format!("((({src_e}) & ~_BS_PTR_TAG_MASK) | ({tag}ul << 56))")
                    }
                } else {
                    format!("(({src_e}) & ~_BS_PTR_TAG_MASK)")
                };
                let dst_ty = ty.unwrap_or(PtxType::U64);
                let a = self.assign_to(&operands[0], &expr, dst_ty)?;
                out.push_str(&a);
                Ok(())
            }
            "isspacep" => {
                let tag = if mods.iter().any(|m| m == "shared") {
                    1u64
                } else if mods.iter().any(|m| m == "local") {
                    2u64
                } else if mods.iter().any(|m| m == "const") {
                    3u64
                } else {
                    0u64
                };
                let src = self.read_as(&operands[1], PtxType::U64)?;
                let a = self.assign_to(&operands[0], &format!("((({src}) >> 56) == {tag}ul)"), PtxType::Pred)?;
                out.push_str(&a);
                Ok(())
            }
            "ld" | "ldu" => self.emit_ld(line, mods, operands, out),
            "st" => self.emit_st(line, mods, operands, out),
            "cvt" => self.emit_cvt(line, mods, operands, out),
            "add" | "sub" | "mul" | "mad" | "fma" | "div" | "rem" | "abs" | "neg" | "min" | "max"
            | "rcp" | "rsqrt" | "sqrt" | "sin" | "cos" | "ex2" | "lg2" => {
                self.emit_arith(line, opcode, mods, operands, out)
            }
            "setp" => self.emit_setp(line, mods, operands, out),
            "selp" => {
                let ty = ty.ok_or_else(|| format!("line {line}: selp missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                let p = self.read_as(&operands[3], PtxType::Pred)?;
                let assign = self.assign_to(&operands[0], &format!("(({p}) ? ({a}) : ({b}))"), ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "slct" => {
                let dst_ty = mods.iter().filter_map(|m| PtxType::from_str(m)).next()
                    .ok_or_else(|| format!("line {line}: slct missing type"))?;
                let cmp_ty = mods.iter().filter_map(|m| PtxType::from_str(m)).nth(1).unwrap_or(dst_ty);
                let a = self.read_as(&operands[1], dst_ty)?;
                let b = self.read_as(&operands[2], dst_ty)?;
                let c = self.read_as(&operands[3], cmp_ty)?;
                let cond = if cmp_ty == PtxType::F64 {
                    format!("(!_f64_isnan({c}) && (({c} & _F64_SIGN_MASK) == 0ul || _f64_iszero({c})))")
                } else {
                    format!("(({c}) >= 0)")
                };
                let assign = self.assign_to(&operands[0], &format!("({cond} ? ({a}) : ({b}))"), dst_ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "and" | "or" | "xor" => {
                let ty = ty.ok_or_else(|| format!("line {line}: {opcode} missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                let op_sym = match opcode {
                    "and" => if ty == PtxType::Pred { "&&" } else { "&" },
                    "or" => if ty == PtxType::Pred { "||" } else { "|" },
                    "xor" => if ty == PtxType::Pred { "!=" } else { "^" },
                    _ => unreachable!(),
                };
                let assign = self.assign_to(&operands[0], &format!("(({a}) {op_sym} ({b}))"), ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "not" => {
                let ty = ty.ok_or_else(|| format!("line {line}: not missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let expr = if ty == PtxType::Pred { format!("(!({a}))") } else { format!("(~({a}))") };
                let assign = self.assign_to(&operands[0], &expr, ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "cnot" => {
                let ty = ty.ok_or_else(|| format!("line {line}: cnot missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let assign = self.assign_to(&operands[0], &format!("((({a}) == 0) ? 1 : 0)"), ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "shl" | "shr" => {
                let ty = ty.ok_or_else(|| format!("line {line}: {opcode} missing type"))?;
                let bits = ty.canonical_reg_bits();
                let a = self.read_as(&operands[1], ty)?;
                let sh = self.read_as(&operands[2], PtxType::U32)?;
                let expr = if opcode == "shl" {
                    format!("((({sh}) >= {bits}u) ? 0 : (({a}) << ({sh})))")
                } else if ty.is_signed() {
                    format!("((({sh}) >= {bits}u) ? ((({a}) < 0) ? -1 : 0) : (({a}) >> ({sh})))")
                } else {
                    format!("((({sh}) >= {bits}u) ? 0 : (({a}) >> ({sh})))")
                };
                let assign = self.assign_to(&operands[0], &expr, ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "lop3" => {
                let a = self.read_as(&operands[1], PtxType::U32)?;
                let b = self.read_as(&operands[2], PtxType::U32)?;
                let c = self.read_as(&operands[3], PtxType::U32)?;
                let lut = self.read_as(&operands[4], PtxType::U32)?;
                let assign = self.assign_to(&operands[0], &format!("_ptx_lop3({a}, {b}, {c}, {lut})"), PtxType::U32)?;
                out.push_str(&assign);
                Ok(())
            }
            "prmt" => {
                let a = self.read_as(&operands[1], PtxType::U32)?;
                let b = self.read_as(&operands[2], PtxType::U32)?;
                let c = self.read_as(&operands[3], PtxType::U32)?;
                let assign = self.assign_to(&operands[0], &format!("_ptx_prmt({a}, {b}, {c}, 0)"), PtxType::U32)?;
                out.push_str(&assign);
                Ok(())
            }
            "bfe" => {
                let ty = ty.ok_or_else(|| format!("line {line}: bfe missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let pos = self.read_as(&operands[2], PtxType::U32)?;
                let len = self.read_as(&operands[3], PtxType::U32)?;
                let expr = match ty {
                    PtxType::S32 => format!("_ptx_bfe_s32({a}, ({pos} & 0xFFu), ({len} & 0xFFu))"),
                    PtxType::U32 | PtxType::B32 => format!("_ptx_bfe_u32({a}, ({pos} & 0xFFu), ({len} & 0xFFu))"),
                    PtxType::U64 | PtxType::B64 => format!(
                        "((({len} & 0xFFu) == 0u || ({pos} & 0xFFu) >= 64u) ? 0ul : ((({a}) >> ({pos} & 0xFFu)) & ((({len} & 0xFFu) >= 64u) ? ~0ul : ((1ul << ({len} & 0xFFu)) - 1ul))))"
                    ),
                    PtxType::S64 => format!(
                        "(long)(((({len} & 0xFFu) == 0u) ? 0ul : ((({pos} & 0xFFu) >= 64u) ? (({a} < 0l) ? ~0ul : 0ul) : (((ulong)({a}) >> ({pos} & 0xFFu))))))"
                    ),
                    _ => return Err(format!("line {line}: unsupported bfe type {ty:?}")),
                };
                let assign = self.assign_to(&operands[0], &expr, ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "bfi" => {
                let ty = ty.ok_or_else(|| format!("line {line}: bfi missing type"))?;
                let f = self.read_as(&operands[1], ty)?;
                let a = self.read_as(&operands[2], ty)?;
                let pos = self.read_as(&operands[3], PtxType::U32)?;
                let len = self.read_as(&operands[4], PtxType::U32)?;
                let expr = if ty.size_bytes() == 8 {
                    format!("_ptx_bfi_u64({f}, {a}, ({pos} & 0xFFu), ({len} & 0xFFu))")
                } else {
                    format!("_ptx_bfi_u32({f}, {a}, ({pos} & 0xFFu), ({len} & 0xFFu))")
                };
                let assign = self.assign_to(&operands[0], &expr, ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "brev" => {
                let ty = ty.ok_or_else(|| format!("line {line}: brev missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let assign = self.assign_to(&operands[0], &format!("reverse_bits({a})"), ty)?;
                out.push_str(&assign);
                Ok(())
            }
            "clz" => {
                let ty = ty.ok_or_else(|| format!("line {line}: clz missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let assign = self.assign_to(&operands[0], &format!("((uint)clz({a}))"), PtxType::U32)?;
                out.push_str(&assign);
                Ok(())
            }
            "popc" => {
                let ty = ty.ok_or_else(|| format!("line {line}: popc missing type"))?;
                let a = self.read_as(&operands[1], ty)?;
                let assign = self.assign_to(&operands[0], &format!("((uint)popcount({a}))"), PtxType::U32)?;
                out.push_str(&assign);
                Ok(())
            }
            "dp4a" => {
                let ta = mods.first().and_then(|m| PtxType::from_str(m)).unwrap_or(PtxType::U32);
                let tb = mods.get(1).and_then(|m| PtxType::from_str(m)).unwrap_or(ta);
                let a = self.read_as(&operands[1], PtxType::U32)?;
                let b = self.read_as(&operands[2], PtxType::U32)?;
                let c = self.read_as(&operands[3], PtxType::U32)?;
                let sa = ta.is_signed();
                let sb = tb.is_signed();
                let assign = self.assign_to(&operands[0], &format!("_ptx_dp4a({a}, {b}, {c}, {sa}, {sb})"), PtxType::U32)?;
                out.push_str(&assign);
                Ok(())
            }
            "shfl" => {
                let mode = if mods.iter().any(|m| m == "idx") {
                    0
                } else if mods.iter().any(|m| m == "up") {
                    1
                } else if mods.iter().any(|m| m == "down") {
                    2
                } else if mods.iter().any(|m| m == "bfly") {
                    3
                } else {
                    return Err(format!("line {line}: unknown shfl mode in {mods:?}"));
                };
                let val = self.read_as(&operands[1], PtxType::U32)?;
                let b = self.read_as(&operands[2], PtxType::U32)?;
                let c = self.read_as(&operands[3], PtxType::U32)?;
                match &operands[0] {
                    Operand::Pair(d_reg, d_pred) => {
                        let _ = write!(out, "{{ bool _sp = false; uint _sv = _ptx_shfl_u32({val}, {b}, {c}, {mode}, _ptx_ctx.laneid, _sp); ");
                        let a1 = self.assign_to(d_reg, "_sv", PtxType::U32)?;
                        let a2 = self.assign_to(d_pred, "_sp", PtxType::Pred)?;
                        let _ = write!(out, "{a1} {a2} }}");
                    }
                    d_reg => {
                        let _ = write!(out, "{{ bool _sp = false; uint _sv = _ptx_shfl_u32({val}, {b}, {c}, {mode}, _ptx_ctx.laneid, _sp); ");
                        let a1 = self.assign_to(d_reg, "_sv", PtxType::U32)?;
                        let _ = write!(out, "{a1} }}");
                    }
                }
                Ok(())
            }
            "vote" => {
                let is_ballot = mods.iter().any(|m| m == "ballot");
                let is_any = mods.iter().any(|m| m == "any");
                let is_all = mods.iter().any(|m| m == "all");
                let is_uni = mods.iter().any(|m| m == "uni");
                let p = self.read_as(&operands[1], PtxType::Pred)?;
                let mask = if operands.len() >= 3 {
                    self.read_as(&operands[2], PtxType::U32)?
                } else {
                    "0xFFFFFFFFu".to_string()
                };
                if is_ballot {
                    let expr = format!("((uint)(simd_vote::vote_t(simd_ballot({p}))) & ({mask}))");
                    let a = self.assign_to(&operands[0], &expr, PtxType::U32)?;
                    out.push_str(&a);
                } else if is_any {
                    let a = self.assign_to(&operands[0], &format!("simd_any({p})"), PtxType::Pred)?;
                    out.push_str(&a);
                } else if is_all {
                    let a = self.assign_to(&operands[0], &format!("simd_all({p})"), PtxType::Pred)?;
                    out.push_str(&a);
                } else if is_uni {
                    let a = self.assign_to(&operands[0], &format!("(simd_all({p}) || !simd_any({p}))"), PtxType::Pred)?;
                    out.push_str(&a);
                } else {
                    return Err(format!("line {line}: unsupported vote mode {mods:?}"));
                }
                Ok(())
            }
            "activemask" => {
                let expr = "(uint)(simd_vote::vote_t(simd_active_threads_mask()))";
                let a = self.assign_to(&operands[0], expr, PtxType::U32)?;
                out.push_str(&a);
                Ok(())
            }
            "atom" | "red" => self.emit_atom(line, opcode == "red", mods, operands, out),
            "sust" | "suld" => self.emit_surf(line, opcode, mods, operands, out),
            other => Err(format!("line {line}: unsupported PTX instruction '{other}.{}'", mods.join("."))),
        }
    }

    fn resolve_mem_addr_with_param(
        &mut self,
        addr_op: &Operand,
        explicit_space: Option<StateSpace>,
    ) -> Result<(StateSpace, Option<ParamBacking>, String), String> {
        let (base_op, offset) = match addr_op {
            Operand::Addr { base, offset } => (base.as_ref(), *offset),
            other => (other, 0),
        };
        match base_op {
            Operand::Symbol(sym, sym_off) => {
                if let Some(vl) = self.param_layouts.get(sym) {
                    let addr = (vl.offset as i64 + *sym_off + offset) as u64;
                    return Ok((StateSpace::Param, vl.param_backing, format!("{addr}ul")));
                }
                if let Some(vl) = self.call_param_layouts.get(sym) {
                    let addr = (vl.offset as i64 + *sym_off + offset) as u64;
                    return Ok((StateSpace::Param, vl.param_backing, format!("{addr}ul")));
                }
                let (sp, expr) = self.symbol_addr_expr(sym, *sym_off + offset)?;
                Ok((explicit_space.unwrap_or(sp), None, expr))
            }
            Operand::Reg(_) => {
                let b = self.read_as(base_op, PtxType::U64)?;
                let expr = if offset == 0 {
                    b
                } else if offset > 0 {
                    format!("(({b}) + {}ul)", offset as u64)
                } else {
                    format!("(({b}) - {}ul)", (-offset) as u64)
                };
                Ok((explicit_space.unwrap_or(StateSpace::Generic), None, expr))
            }
            Operand::ImmInt(v) => {
                let a = (*v as i64 + offset) as u64;
                Ok((explicit_space.unwrap_or(StateSpace::Generic), None, format!("{a}ul")))
            }
            other => Err(format!("invalid memory address operand {other:?}")),
        }
    }

    fn resolve_mem_addr(&mut self, addr_op: &Operand, explicit_space: Option<StateSpace>) -> Result<(StateSpace, String), String> {
        let (sp, _, expr) = self.resolve_mem_addr_with_param(addr_op, explicit_space)?;
        Ok((sp, expr))
    }

    fn emit_seq_cst_fence(space: StateSpace, out: &mut String) {
        match space {
            StateSpace::Shared => out.push_str(
                "atomic_thread_fence(mem_flags::mem_device_and_threadgroup, memory_order_seq_cst, thread_scope_threadgroup); ",
            ),
            StateSpace::Global | StateSpace::Generic | StateSpace::Reg => out.push_str(
                "atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device); ",
            ),
            _ => {}
        }
    }

    fn emit_ld(&mut self, line: usize, mods: &[String], operands: &[Operand], out: &mut String) -> Result<(), String> {
        let ty = find_last_type(mods).ok_or_else(|| format!("line {line}: ld missing type"))?;
        let explicit_space = find_space(mods);
        let is_vol = mods.iter().any(|m| m == "volatile" || m == "relaxed" || m == "acquire");
        let has_acq = mods.iter().any(|m| m == "acquire");
        let vec_len = if mods.iter().any(|m| m == "v4") {
            4
        } else if mods.iter().any(|m| m == "v2") {
            2
        } else {
            1
        };
        let (space, pback, addr_expr) = self.resolve_mem_addr_with_param(&operands[1], explicit_space)?;
        let msl_t = msl_scalar_mem_type(ty);
        let esz = ty.size_bytes();

        let dsts: Vec<&Operand> = match &operands[0] {
            Operand::Vec(v) => v.iter().collect(),
            single => vec![single],
        };
        if dsts.len() != vec_len {
            return Err(format!("line {line}: ld vector len mismatch"));
        }

        let _ = write!(out, "{{ ulong _la = ({addr_expr}); ");
        if is_vol && vec_len == 2 && esz == 4
            && matches!(space, StateSpace::Global | StateSpace::Generic | StateSpace::Reg)
        {
            self.uses_locks = true;
            match space {
                StateSpace::Global => {
                    let _ = write!(
                        out,
                        "uint2 _lv = as_type<uint2>(_ptx_ld_volatile_dev_u64(_ptx_ctx, (device const uchar*)(_la & ~_BS_PTR_TAG_MASK))); "
                    );
                }
                _ => {
                    let _ = write!(
                        out,
                        "uint2 _lv; if ((_la >> 56) == 0ul) {{ _lv = as_type<uint2>(_ptx_ld_volatile_dev_u64(_ptx_ctx, (device const uchar*)_la)); }} else {{ _lv.x = as_type<uint>(_ptx_ld_generic<{msl_t}>(_ptx_ctx, _la)); _lv.y = as_type<uint>(_ptx_ld_generic<{msl_t}>(_ptx_ctx, (_la + 4ul))); }} "
                    );
                }
            }
            let a0 = self.assign_to(dsts[0], &format!("as_type<{msl_t}>(_lv.x)"), ty)?;
            let a1 = self.assign_to(dsts[1], &format!("as_type<{msl_t}>(_lv.y)"), ty)?;
            let _ = write!(out, "{a0} {a1} ");
        } else if is_vol && vec_len == 2 && esz == 4 && space == StateSpace::Shared && self.spilled_smem {
            self.uses_locks = true;
            let _ = write!(
                out,
                "uint2 _lv; if (((uint)(_la) & 0x80000000u) != 0u) {{ _lv.x = as_type<uint>(*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, _la)); _lv.y = as_type<uint>(*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, (_la + 4ul))); }} else {{ _lv = as_type<uint2>(_ptx_ld_volatile_dev_u64(_ptx_ctx, _ptx_ctx.spill_smem + (_la & 0x3FFFFFFFul))); }} "
            );
            let a0 = self.assign_to(dsts[0], &format!("as_type<{msl_t}>(_lv.x)"), ty)?;
            let a1 = self.assign_to(dsts[1], &format!("as_type<{msl_t}>(_lv.y)"), ty)?;
            let _ = write!(out, "{a0} {a1} ");
        } else {
            for (i, d) in dsts.iter().enumerate() {
                let elem_off = (i as u32) * esz;
                let e_addr = if elem_off == 0 { "_la".to_string() } else { format!("(_la + {elem_off}ul)") };
                let read_e = match space {
                    StateSpace::Param => match pback {
                        Some(ParamBacking::ThreadCallBuf) => format!("_ptx_read_bytes_dev<{msl_t}>(_cparams + (uint){e_addr})"),
                        Some(ParamBacking::ThreadFnBuf) => format!("_ptx_read_bytes_dev<{msl_t}>(_fn_params_buf + (uint){e_addr})"),
                        Some(ParamBacking::ThreadRet(ri)) => format!("_ptx_read_bytes_dev<{msl_t}>(_ret_{ri} + (uint){e_addr})"),
                        _ => format!("_ptx_read_bytes_const<{msl_t}>(_ptx_ctx.params + (uint){e_addr})"),
                    },
                    StateSpace::Const => format!("_ptx_read_bytes_dev<{msl_t}>(_ptx_ctx.consts + ({e_addr} & ~_BS_PTR_TAG_MASK))"),
                    StateSpace::Local => format!("_ptx_read_bytes_dev<{msl_t}>(_ptx_ctx.lmem + (uint)({e_addr} & ~_BS_PTR_TAG_MASK))"),
                    StateSpace::Shared => {
                        if self.spilled_smem {
                            if is_vol && esz == 4 {
                                format!("((((uint)({e_addr}) & 0x80000000u) != 0u) ? (*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr})) : as_type<{msl_t}>(_ptx_ld_volatile_dev_u32(_ptx_ctx.spill_smem + ({e_addr} & 0x3FFFFFFFul))))")
                            } else if is_vol && esz == 8 {
                                self.uses_locks = true;
                                format!("((((uint)({e_addr}) & 0x80000000u) != 0u) ? (*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr})) : as_type<{msl_t}>(_ptx_ld_volatile_dev_u64(_ptx_ctx, _ptx_ctx.spill_smem + ({e_addr} & 0x3FFFFFFFul))))")
                            } else {
                                format!("_ptx_ld_shared_spilled<{msl_t}>(_ptx_ctx, {e_addr})")
                            }
                        } else if is_vol {
                            format!("(*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr}))")
                        } else {
                            format!("_ptx_read_bytes_tg<{msl_t}>(_ptx_smem_ptr(_ptx_ctx, {e_addr}))")
                        }
                    }
                    StateSpace::Global => {
                        if is_vol && esz == 4 {
                            format!("as_type<{msl_t}>(_ptx_ld_volatile_dev_u32((device const uchar*)({e_addr} & ~_BS_PTR_TAG_MASK)))")
                        } else if is_vol && esz == 8 {
                            self.uses_locks = true;
                            format!("as_type<{msl_t}>(_ptx_ld_volatile_dev_u64(_ptx_ctx, (device const uchar*)({e_addr} & ~_BS_PTR_TAG_MASK)))")
                        } else {
                            format!("_ptx_read_bytes_dev<{msl_t}>((device const uchar*)({e_addr} & ~_BS_PTR_TAG_MASK))")
                        }
                    }
                    StateSpace::Generic | StateSpace::Reg => {
                        if is_vol && esz == 4 {
                            format!("((({e_addr} >> 56) == 0ul) ? as_type<{msl_t}>(_ptx_ld_volatile_dev_u32((device const uchar*){e_addr})) : _ptx_ld_generic<{msl_t}>(_ptx_ctx, {e_addr}))")
                        } else if is_vol && esz == 8 {
                            self.uses_locks = true;
                            format!("((({e_addr} >> 56) == 0ul) ? as_type<{msl_t}>(_ptx_ld_volatile_dev_u64(_ptx_ctx, (device const uchar*){e_addr})) : _ptx_ld_generic<{msl_t}>(_ptx_ctx, {e_addr}))")
                        } else {
                            format!("_ptx_ld_generic<{msl_t}>(_ptx_ctx, {e_addr})")
                        }
                    }
                };
                let assign = self.assign_to(d, &read_e, ty)?;
                let _ = write!(out, "{assign} ");
            }
        }
        if has_acq {
            Self::emit_seq_cst_fence(space, out);
        }
        out.push('}');
        Ok(())
    }

    fn emit_st(&mut self, line: usize, mods: &[String], operands: &[Operand], out: &mut String) -> Result<(), String> {
        let ty = find_last_type(mods).ok_or_else(|| format!("line {line}: st missing type"))?;
        let explicit_space = find_space(mods);
        let is_vol = mods.iter().any(|m| m == "volatile" || m == "relaxed" || m == "release");
        let has_rel = mods.iter().any(|m| m == "release");
        let vec_len = if mods.iter().any(|m| m == "v4") {
            4
        } else if mods.iter().any(|m| m == "v2") {
            2
        } else {
            1
        };
        let (space, pback, addr_expr) = self.resolve_mem_addr_with_param(&operands[0], explicit_space)?;
        let msl_t = msl_scalar_mem_type(ty);
        let esz = ty.size_bytes();

        let srcs: Vec<&Operand> = match &operands[1] {
            Operand::Vec(v) => v.iter().collect(),
            single => vec![single],
        };
        if srcs.len() != vec_len {
            return Err(format!("line {line}: st vector len mismatch"));
        }

        let _ = write!(out, "{{ ulong _sa = ({addr_expr}); ");
        if has_rel {
            Self::emit_seq_cst_fence(space, out);
        }
        if is_vol && vec_len == 2 && esz == 4
            && matches!(space, StateSpace::Global | StateSpace::Generic | StateSpace::Reg)
        {
            self.uses_locks = true;
            let v0 = self.read_as(srcs[0], ty)?;
            let v1 = self.read_as(srcs[1], ty)?;
            match space {
                StateSpace::Global => {
                    let _ = write!(
                        out,
                        "_ptx_st_volatile_dev_u64(_ptx_ctx, (device uchar*)(_sa & ~_BS_PTR_TAG_MASK), as_type<ulong>(uint2(as_type<uint>({v0}), as_type<uint>({v1})))); "
                    );
                }
                _ => {
                    let _ = write!(
                        out,
                        "if ((_sa >> 56) == 0ul) {{ _ptx_st_volatile_dev_u64(_ptx_ctx, (device uchar*)_sa, as_type<ulong>(uint2(as_type<uint>({v0}), as_type<uint>({v1})))); }} else {{ _ptx_st_generic<{msl_t}>(_ptx_ctx, (_sa + 4ul), {v1}); _ptx_st_generic<{msl_t}>(_ptx_ctx, _sa, {v0}); }} "
                    );
                }
            }
        } else if is_vol && vec_len == 2 && esz == 4 && space == StateSpace::Shared && self.spilled_smem {
            self.uses_locks = true;
            let v0 = self.read_as(srcs[0], ty)?;
            let v1 = self.read_as(srcs[1], ty)?;
            let _ = write!(
                out,
                "if (((uint)(_sa) & 0x80000000u) != 0u) {{ *(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, (_sa + 4ul)) = {v1}; *(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, _sa) = {v0}; }} else {{ _ptx_st_volatile_dev_u64(_ptx_ctx, _ptx_ctx.spill_smem + (_sa & 0x3FFFFFFFul), as_type<ulong>(uint2(as_type<uint>({v0}), as_type<uint>({v1})))); }} "
            );
        } else {
            let indices: Vec<usize> = if is_vol && vec_len > 1 {
                (0..srcs.len()).rev().collect()
            } else {
                (0..srcs.len()).collect()
            };
            for i in indices {
                let s = srcs[i];
                let val_e = self.read_as(s, ty)?;
                let elem_off = (i as u32) * esz;
                let e_addr = if elem_off == 0 { "_sa".to_string() } else { format!("(_sa + {elem_off}ul)") };
                let typed_v = val_e;
                match space {
                    StateSpace::Param => match pback {
                        Some(ParamBacking::ThreadRet(ri)) => {
                            let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>(_ret_{ri} + (uint){e_addr}, {typed_v}); ");
                        }
                        Some(ParamBacking::ThreadFnBuf) => {
                            let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>(_fn_params_buf + (uint){e_addr}, {typed_v}); ");
                        }
                        _ => {
                            let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>(_cparams + (uint){e_addr}, {typed_v}); ");
                        }
                    },
                    StateSpace::Local => {
                        let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>(_ptx_ctx.lmem + (uint)({e_addr} & ~_BS_PTR_TAG_MASK), {typed_v}); ");
                    }
                    StateSpace::Shared => {
                        if self.spilled_smem {
                            if is_vol && esz == 4 {
                                let _ = write!(out, "if (((uint)({e_addr}) & 0x80000000u) != 0u) {{ *(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr}) = {typed_v}; }} else {{ _ptx_st_volatile_dev_u32(_ptx_ctx.spill_smem + ({e_addr} & 0x3FFFFFFFul), as_type<uint>({typed_v})); }} ");
                            } else if is_vol && esz == 8 {
                                self.uses_locks = true;
                                let _ = write!(out, "if (((uint)({e_addr}) & 0x80000000u) != 0u) {{ *(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr}) = {typed_v}; }} else {{ _ptx_st_volatile_dev_u64(_ptx_ctx, _ptx_ctx.spill_smem + ({e_addr} & 0x3FFFFFFFul), as_type<ulong>({typed_v})); }} ");
                            } else {
                                let _ = write!(out, "_ptx_st_shared_spilled<{msl_t}>(_ptx_ctx, {e_addr}, {typed_v}); ");
                            }
                        } else if is_vol {
                            let _ = write!(out, "*(volatile threadgroup {msl_t}*)_ptx_smem_ptr(_ptx_ctx, {e_addr}) = {typed_v}; ");
                        } else {
                            let _ = write!(out, "_ptx_write_bytes_tg<{msl_t}>(_ptx_smem_ptr(_ptx_ctx, {e_addr}), {typed_v}); ");
                        }
                    }
                    StateSpace::Global => {
                        if is_vol && esz == 4 {
                            let _ = write!(out, "_ptx_st_volatile_dev_u32((device uchar*)({e_addr} & ~_BS_PTR_TAG_MASK), as_type<uint>({typed_v})); ");
                        } else if is_vol && esz == 8 {
                            self.uses_locks = true;
                            let _ = write!(out, "_ptx_st_volatile_dev_u64(_ptx_ctx, (device uchar*)({e_addr} & ~_BS_PTR_TAG_MASK), as_type<ulong>({typed_v})); ");
                        } else {
                            let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>((device uchar*)({e_addr} & ~_BS_PTR_TAG_MASK), {typed_v}); ");
                        }
                    }
                    StateSpace::Const => {
                        let _ = write!(out, "_ptx_write_bytes_dev<{msl_t}>(_ptx_ctx.consts + ({e_addr} & ~_BS_PTR_TAG_MASK), {typed_v}); ");
                    }
                    StateSpace::Generic | StateSpace::Reg => {
                        if is_vol && esz == 4 {
                            let _ = write!(
                                out,
                                "if (({e_addr} >> 56) == 0ul) {{ _ptx_st_volatile_dev_u32((device uchar*){e_addr}, as_type<uint>({typed_v})); }} else {{ _ptx_st_generic<{msl_t}>(_ptx_ctx, {e_addr}, {typed_v}); }} "
                            );
                        } else if is_vol && esz == 8 {
                            self.uses_locks = true;
                            let _ = write!(
                                out,
                                "if (({e_addr} >> 56) == 0ul) {{ _ptx_st_volatile_dev_u64(_ptx_ctx, (device uchar*){e_addr}, as_type<ulong>({typed_v})); }} else {{ _ptx_st_generic<{msl_t}>(_ptx_ctx, {e_addr}, {typed_v}); }} "
                            );
                        } else {
                            let _ = write!(out, "_ptx_st_generic<{msl_t}>(_ptx_ctx, {e_addr}, {typed_v}); ");
                        }
                    }
                }
            }
        }
        out.push('}');
        Ok(())
    }

    fn emit_cvt(&mut self, line: usize, mods: &[String], operands: &[Operand], out: &mut String) -> Result<(), String> {
        let mut types = mods.iter().filter_map(|m| PtxType::from_str(m));
        let dst_ty = types.next().ok_or_else(|| format!("line {line}: cvt missing dst type"))?;
        let src_ty = types.next().ok_or_else(|| format!("line {line}: cvt missing src type"))?;
        let sat = mods.iter().any(|m| m == "sat");
        let rnd = mods.iter().find(|m| matches!(m.as_str(), "rn" | "rz" | "rm" | "rp" | "rni" | "rzi" | "rmi" | "rpi")).map(|s| s.as_str());

        let src = self.read_as(&operands[1], src_ty)?;
        let mut expr = match (dst_ty, src_ty) {
            (PtxType::F64, PtxType::F64) => match rnd {
                Some("rni") | Some("rn") => format!("_f64_round_int({src}, 0)"),
                Some("rzi") | Some("rz") => format!("_f64_round_int({src}, 1)"),
                Some("rmi") | Some("rm") => format!("_f64_round_int({src}, 2)"),
                Some("rpi") | Some("rp") => format!("_f64_round_int({src}, 3)"),
                _ => src,
            },
            (PtxType::F64, PtxType::F32) => format!("_f64_from_f32({src})"),
            (PtxType::F64, PtxType::F16) => format!("_f64_from_f32((float)as_type<half>((ushort)({src})))"),
            (PtxType::F64, _) => {
                if src_ty.is_signed() {
                    format!("_f64_from_s64((long)({src}))")
                } else {
                    format!("_f64_from_u64((ulong)({src}))")
                }
            }
            (PtxType::F32, PtxType::F64) => format!("_f64_to_f32({src})"),
            (PtxType::F16, PtxType::F64) => format!("((ushort)as_type<ushort>((half)_f64_to_f32({src})))"),
            (dt, PtxType::F64) => {
                let adj = match rnd {
                    Some("rmi") | Some("rm") => format!("_f64_round_int({src}, 2)"),
                    Some("rpi") | Some("rp") => format!("_f64_round_int({src}, 3)"),
                    _ => src.clone(),
                };
                let rn = matches!(rnd, Some("rn") | Some("rni"));
                if dt.is_signed() {
                    format!("(({})_f64_to_s64({adj}, {rn}))", msl_reg_type(dt))
                } else {
                    format!("(({})_f64_to_u64({adj}, {rn}))", msl_reg_type(dt))
                }
            }
            (PtxType::F32, PtxType::F32) => match rnd {
                Some("rni") => format!("rint({src})"),
                Some("rzi") => format!("trunc({src})"),
                Some("rmi") => format!("floor({src})"),
                Some("rpi") => format!("ceil({src})"),
                _ => src,
            },
            (PtxType::F32, PtxType::F16) => format!("((float)as_type<half>((ushort)({src})))"),
            (PtxType::F16, PtxType::F32) => format!("((ushort)as_type<ushort>((half)({src})))"),
            (dt, PtxType::F32) => {
                let r = match rnd {
                    Some("rn") | Some("rni") => format!("rint({src})"),
                    Some("rz") | Some("rzi") => format!("trunc({src})"),
                    Some("rm") | Some("rmi") => format!("floor({src})"),
                    Some("rp") | Some("rpi") => format!("ceil({src})"),
                    _ => src,
                };
                format!("(({})({r}))", msl_reg_type(dt))
            }
            (PtxType::F32, _) => format!("((float)({src}))"),
            (PtxType::F16, _) => format!("((ushort)as_type<ushort>((half)({src})))"),
            (dt, PtxType::F16) => format!("(({})((float)as_type<half>((ushort)({src}))))", msl_reg_type(dt)),
            (dt, _) => format!("(({})({src}))", msl_reg_type(dt)),
        };

        if sat {
            if dst_ty == PtxType::F32 {
                expr = format!("clamp(({expr}), 0.0f, 1.0f)");
            } else if dst_ty == PtxType::F64 {
                expr = format!("_f64_min(_f64_max(({expr}), 0ul), 0x3FF0000000000000ul)");
            }
        }
        let assign = self.assign_to(&operands[0], &expr, dst_ty)?;
        out.push_str(&assign);
        Ok(())
    }

    fn emit_arith(
        &mut self,
        line: usize,
        opcode: &str,
        mods: &[String],
        operands: &[Operand],
        out: &mut String,
    ) -> Result<(), String> {
        let ty = find_last_type(mods).ok_or_else(|| format!("line {line}: {opcode} missing type"))?;
        let is_f64 = ty == PtxType::F64;
        let is_f32 = ty == PtxType::F32;

        let expr = match opcode {
            "add" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                if is_f64 { format!("_f64_add({a}, {b})") } else { format!("(({a}) + ({b}))") }
            }
            "sub" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                if is_f64 { format!("_f64_sub({a}, {b})") } else { format!("(({a}) - ({b}))") }
            }
            "mul" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                let mode = mods.first().map(|s| s.as_str()).unwrap_or("");
                if is_f64 {
                    format!("_f64_mul({a}, {b})")
                } else if mode == "hi" {
                    match ty {
                        PtxType::S32 => format!("((int)(((long)({a}) * (long)({b})) >> 32))"),
                        PtxType::U32 => format!("((uint)(((ulong)({a}) * (ulong)({b})) >> 32))"),
                        PtxType::S16 => format!("((short)(((int)({a}) * (int)({b})) >> 16))"),
                        PtxType::U16 => format!("((ushort)(((uint)({a}) * (uint)({b})) >> 16))"),
                        _ => format!("({{ ulong _hi, _lo; _u64_mul128((ulong){a}, (ulong){b}, _hi, _lo); _hi; }})"),
                    }
                } else if mode == "wide" {
                    let wide_ty = match ty {
                        PtxType::S16 => PtxType::S32,
                        PtxType::U16 => PtxType::U32,
                        PtxType::S32 => PtxType::S64,
                        PtxType::U32 => PtxType::U64,
                        _ => return Err(format!("line {line}: invalid mul.wide type {ty:?}")),
                    };
                    let wt = msl_reg_type(wide_ty);
                    let wexpr = format!("(({wt})({a}) * ({wt})({b}))");
                    let assign = self.assign_to(&operands[0], &wexpr, wide_ty)?;
                    out.push_str(&assign);
                    return Ok(());
                } else {
                    format!("(({a}) * ({b}))")
                }
            }
            "mad" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                let mode = mods.first().map(|s| s.as_str()).unwrap_or("");
                if mode == "wide" {
                    let wide_ty = match ty {
                        PtxType::S16 => PtxType::S32,
                        PtxType::U16 => PtxType::U32,
                        PtxType::S32 => PtxType::S64,
                        PtxType::U32 => PtxType::U64,
                        _ => return Err(format!("line {line}: invalid mad.wide type {ty:?}")),
                    };
                    let c = self.read_as(&operands[3], wide_ty)?;
                    let wt = msl_reg_type(wide_ty);
                    let wexpr = format!("((({wt})({a}) * ({wt})({b})) + ({c}))");
                    let assign = self.assign_to(&operands[0], &wexpr, wide_ty)?;
                    out.push_str(&assign);
                    return Ok(());
                }
                let c = self.read_as(&operands[3], ty)?;
                if is_f64 {
                    format!("_f64_fma({a}, {b}, {c})")
                } else if mode == "hi" {
                    match ty {
                        PtxType::S32 => format!("(((int)(((long)({a}) * (long)({b})) >> 32)) + ({c}))"),
                        PtxType::U32 => format!("(((uint)(((ulong)({a}) * (ulong)({b})) >> 32)) + ({c}))"),
                        _ => format!("((({a}) * ({b})) + ({c}))"),
                    }
                } else {
                    format!("((({a}) * ({b})) + ({c}))")
                }
            }
            "fma" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                let c = self.read_as(&operands[3], ty)?;
                if is_f64 { format!("_f64_fma({a}, {b}, {c})") } else { format!("fma({a}, {b}, {c})") }
            }
            "div" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                if is_f64 { format!("_f64_div({a}, {b})") } else { format!("(({a}) / ({b}))") }
            }
            "rem" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                format!("(({a}) % ({b}))")
            }
            "abs" => {
                let a = self.read_as(&operands[1], ty)?;
                if is_f64 { format!("_f64_abs({a})") } else if is_f32 { format!("fabs({a})") } else { format!("abs({a})") }
            }
            "neg" => {
                let a = self.read_as(&operands[1], ty)?;
                if is_f64 { format!("_f64_neg({a})") } else { format!("(-({a}))") }
            }
            "min" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                if is_f64 { format!("_f64_min({a}, {b})") } else if is_f32 { format!("fmin({a}, {b})") } else { format!("min({a}, {b})") }
            }
            "max" => {
                let a = self.read_as(&operands[1], ty)?;
                let b = self.read_as(&operands[2], ty)?;
                if is_f64 { format!("_f64_max({a}, {b})") } else if is_f32 { format!("fmax({a}, {b})") } else { format!("max({a}, {b})") }
            }
            "rcp" => {
                let a = self.read_as(&operands[1], ty)?;
                if is_f64 { format!("_f64_rcp({a})") } else { format!("(1.0f / ({a}))") }
            }
            "rsqrt" => {
                let a = self.read_as(&operands[1], ty)?;
                if is_f64 { format!("_f64_rcp(_f64_sqrt({a}))") } else { format!("rsqrt({a})") }
            }
            "sqrt" => {
                let a = self.read_as(&operands[1], ty)?;
                if is_f64 { format!("_f64_sqrt({a})") } else { format!("sqrt({a})") }
            }
            "sin" => {
                let a = self.read_as(&operands[1], ty)?;
                format!("sin({a})")
            }
            "cos" => {
                let a = self.read_as(&operands[1], ty)?;
                format!("cos({a})")
            }
            "ex2" => {
                let a = self.read_as(&operands[1], ty)?;
                format!("exp2({a})")
            }
            "lg2" => {
                let a = self.read_as(&operands[1], ty)?;
                format!("log2({a})")
            }
            _ => unreachable!(),
        };

        let assign = self.assign_to(&operands[0], &expr, ty)?;
        out.push_str(&assign);
        Ok(())
    }

    fn emit_setp(&mut self, line: usize, mods: &[String], operands: &[Operand], out: &mut String) -> Result<(), String> {
        let ty = find_last_type(mods).ok_or_else(|| format!("line {line}: setp missing type"))?;
        let cmp = mods.first().map(|s| s.as_str()).ok_or_else(|| format!("line {line}: setp missing cmp"))?;
        let bool_op = mods.get(1).and_then(|s| match s.as_str() {
            "and" => Some("&&"),
            "or" => Some("||"),
            "xor" => Some("!="),
            _ => None,
        });

        let a = self.read_as(&operands[1], ty)?;
        let b = self.read_as(&operands[2], ty)?;
        let cmp_expr = if ty == PtxType::F64 {
            let code = match cmp {
                "eq" => 0, "ne" => 1, "lt" => 2, "le" => 3, "gt" => 4, "ge" => 5,
                "num" => 6, "nan" => 7,
                "equ" => 8, "neu" => 9, "ltu" => 10, "leu" => 11, "gtu" => 12, "geu" => 13,
                other => return Err(format!("line {line}: unsupported setp.f64 cmp '{other}'")),
            };
            format!("_f64_setp({a}, {b}, {code})")
        } else if ty == PtxType::F32 {
            match cmp {
                "eq" => format!("(!isnan({a}) && !isnan({b}) && ({a} == {b}))"),
                "ne" => format!("(!isnan({a}) && !isnan({b}) && ({a} != {b}))"),
                "lt" => format!("(!isnan({a}) && !isnan({b}) && ({a} < {b}))"),
                "le" => format!("(!isnan({a}) && !isnan({b}) && ({a} <= {b}))"),
                "gt" => format!("(!isnan({a}) && !isnan({b}) && ({a} > {b}))"),
                "ge" => format!("(!isnan({a}) && !isnan({b}) && ({a} >= {b}))"),
                "equ" => format!("(isnan({a}) || isnan({b}) || ({a} == {b}))"),
                "neu" => format!("(isnan({a}) || isnan({b}) || ({a} != {b}))"),
                "ltu" => format!("(isnan({a}) || isnan({b}) || ({a} < {b}))"),
                "leu" => format!("(isnan({a}) || isnan({b}) || ({a} <= {b}))"),
                "gtu" => format!("(isnan({a}) || isnan({b}) || ({a} > {b}))"),
                "geu" => format!("(isnan({a}) || isnan({b}) || ({a} >= {b}))"),
                "num" => format!("(!isnan({a}) && !isnan({b}))"),
                "nan" => format!("(isnan({a}) || isnan({b}))"),
                other => return Err(format!("line {line}: unsupported setp.f32 cmp '{other}'")),
            }
        } else {
            let sym = match cmp {
                "eq" => "==",
                "ne" => "!=",
                "lt" | "lo" => "<",
                "le" | "ls" => "<=",
                "gt" | "hi" => ">",
                "ge" | "hs" => ">=",
                other => return Err(format!("line {line}: unsupported setp int cmp '{other}'")),
            };
            format!("(({a}) {sym} ({b}))")
        };

        let (p_expr, q_expr) = if let Some(bop) = bool_op {
            let c_op = operands.get(3).ok_or_else(|| format!("line {line}: setp.{bop} missing 3rd source"))?;
            let c = self.read_as(c_op, PtxType::Pred)?;
            (format!("(({cmp_expr}) {bop} ({c}))"), format!("((!({cmp_expr})) {bop} ({c}))"))
        } else {
            (cmp_expr.clone(), format!("(!({cmp_expr}))"))
        };

        match &operands[0] {
            Operand::Pair(p_dst, q_dst) => {
                let _ = write!(out, "{{ bool _c1 = {p_expr}; bool _c2 = {q_expr}; ");
                let s1 = self.assign_to(p_dst, "_c1", PtxType::Pred)?;
                let s2 = self.assign_to(q_dst, "_c2", PtxType::Pred)?;
                let _ = write!(out, "{s1} {s2} }}");
            }
            p_dst => {
                let s1 = self.assign_to(p_dst, &p_expr, PtxType::Pred)?;
                out.push_str(&s1);
            }
        }
        Ok(())
    }

    fn emit_atom(
        &mut self,
        line: usize,
        is_red: bool,
        mods: &[String],
        operands: &[Operand],
        out: &mut String,
    ) -> Result<(), String> {
        let ty = find_last_type(mods).ok_or_else(|| format!("line {line}: atom/red missing type"))?;
        let explicit_space = find_space(mods);
        let op_name = mods.iter().find(|m| {
            matches!(m.as_str(), "add" | "sub" | "and" | "or" | "xor" | "min" | "max" | "exch" | "cas" | "inc" | "dec")
        }).map(|s| s.as_str()).ok_or_else(|| format!("line {line}: atom/red missing op in {mods:?}"))?;

        let (addr_op, src_idx) = if is_red { (&operands[0], 1usize) } else { (&operands[1], 2usize) };
        let (space, addr_expr) = self.resolve_mem_addr(addr_op, explicit_space)?;

        let op_code = match (op_name, ty) {
            ("add", PtxType::F32 | PtxType::F64) => 11,
            ("add", _) => 0,
            ("sub", _) => 1,
            ("and", _) => 2,
            ("or", _) => 3,
            ("xor", _) => 4,
            ("min", PtxType::S32 | PtxType::S64) => 6,
            ("min", _) => 5,
            ("max", PtxType::S32 | PtxType::S64) => 8,
            ("max", _) => 7,
            ("exch", _) => 9,
            ("cas", _) => 10,
            _ => return Err(format!("line {line}: unsupported atom op {op_name}.{ty:?}")),
        };

        if ty.size_bytes() == 8 {
            // Fast path for red.global.{min,max}.u64 using Metal native atomic_min/max_explicit!
            if is_red && space == StateSpace::Global && ty == PtxType::U64 && (op_code == 5 || op_code == 7) {
                let v1 = self.read_as(&operands[src_idx], PtxType::U64)?;
                let fn_name = if op_code == 5 { "atomic_min_explicit" } else { "atomic_max_explicit" };
                let _ = write!(out, "{fn_name}((device atomic_ulong*)(({addr_expr}) & ~_BS_PTR_TAG_MASK), {v1}, memory_order_relaxed);");
                return Ok(());
            }
            self.uses_locks = true;
            let v1 = self.read_as(&operands[src_idx], PtxType::U64)?;
            let v2 = if op_code == 10 {
                self.read_as(&operands[src_idx + 1], PtxType::U64)?
            } else {
                "0ul".to_string()
            };
            if space != StateSpace::Global {
                self.uses_smem_lock = true;
            }
            let call = match space {
                StateSpace::Shared => {
                    if self.spilled_smem {
                        format!("_ptx_atom64_shared_spilled(_ptx_ctx, {addr_expr}, {op_code}, {v1}, {v2})")
                    } else {
                        format!("_ptx_atom64_tg(_ptx_ctx, _ptx_smem_ptr(_ptx_ctx, {addr_expr}), {op_code}, {v1}, {v2})")
                    }
                }
                StateSpace::Global => format!("_ptx_atom64_dev(_ptx_ctx, (device uchar*)(({addr_expr}) & ~_BS_PTR_TAG_MASK), {op_code}, {v1}, {v2})"),
                _ => format!("_ptx_atom64_gen(_ptx_ctx, {addr_expr}, {op_code}, {v1}, {v2})"),
            };
            if is_red {
                let _ = write!(out, "(void){call};");
            } else {
                let a = self.assign_to(&operands[0], &call, ty)?;
                out.push_str(&a);
            }
            return Ok(());
        }

        // 32-bit atomics
        let v1_u32 = if ty == PtxType::F32 {
            let f = self.read_as(&operands[src_idx], PtxType::F32)?;
            format!("as_type<uint>((float)({f}))")
        } else {
            self.read_as(&operands[src_idx], PtxType::U32)?
        };
        let v2_u32 = if op_code == 10 {
            self.read_as(&operands[src_idx + 1], PtxType::U32)?
        } else {
            "0u".to_string()
        };
        let call = match space {
            StateSpace::Shared => {
                if self.spilled_smem {
                    format!("_ptx_atom32_shared_spilled(_ptx_ctx, {addr_expr}, {op_code}, {v1_u32}, {v2_u32})")
                } else {
                    format!("_ptx_atom32_tg(_ptx_smem_ptr(_ptx_ctx, {addr_expr}), {op_code}, {v1_u32}, {v2_u32})")
                }
            }
            StateSpace::Global => format!("_ptx_atom32_dev((device uchar*)(({addr_expr}) & ~_BS_PTR_TAG_MASK), {op_code}, {v1_u32}, {v2_u32})"),
            _ => format!("_ptx_atom32_gen(_ptx_ctx, {addr_expr}, {op_code}, {v1_u32}, {v2_u32})"),
        };
        if is_red {
            let _ = write!(out, "(void){call};");
        } else {
            let ret_expr = if ty == PtxType::F32 {
                format!("as_type<float>({call})")
            } else {
                call
            };
            let a = self.assign_to(&operands[0], &ret_expr, ty)?;
            out.push_str(&a);
        }
        Ok(())
    }

    fn emit_surf(&mut self, line: usize, opcode: &str, mods: &[String], operands: &[Operand], out: &mut String) -> Result<(), String> {
        self.uses_surfaces = true;
        let bound_mode = if mods.iter().any(|m| m == "clamp") { 1 } else if mods.iter().any(|m| m == "zero") { 2 } else { 0 };
        if opcode == "sust" {
            let Operand::TexAddr { obj, coords } = &operands[0] else {
                return Err(format!("line {line}: sust expected [obj, {{coords}}]"));
            };
            let obj_e = self.read_as(obj, PtxType::U64)?;
            let x_e = self.read_as(&coords[0], PtxType::S32)?;
            let y_e = if coords.len() >= 2 { self.read_as(&coords[1], PtxType::S32)? } else { "0".to_string() };
            let vals: Vec<&Operand> = match &operands[1] {
                Operand::Vec(v) => v.iter().collect(),
                single => vec![single],
            };
            for (i, v) in vals.iter().enumerate() {
                let ve = self.read_as(v, PtxType::U32)?;
                let xoff = (i as i32) * 4;
                let _ = write!(out, "_ptx_sust_2d_b32(_ptx_ctx, {obj_e}, ({x_e}) + {xoff}, {y_e}, {ve}, {bound_mode}); ");
            }
            return Ok(());
        }
        if opcode == "suld" {
            let Operand::TexAddr { obj, coords } = &operands[1] else {
                return Err(format!("line {line}: suld expected [obj, {{coords}}]"));
            };
            let obj_e = self.read_as(obj, PtxType::U64)?;
            let x_e = self.read_as(&coords[0], PtxType::S32)?;
            let y_e = if coords.len() >= 2 { self.read_as(&coords[1], PtxType::S32)? } else { "0".to_string() };
            let dsts: Vec<&Operand> = match &operands[0] {
                Operand::Vec(v) => v.iter().collect(),
                single => vec![single],
            };
            for (i, d) in dsts.iter().enumerate() {
                let xoff = (i as i32) * 4;
                let call = format!("_ptx_suld_2d_b32(_ptx_ctx, {obj_e}, ({x_e}) + {xoff}, {y_e}, {bound_mode})");
                let a = self.assign_to(d, &call, PtxType::U32)?;
                let _ = write!(out, "{a} ");
            }
            return Ok(());
        }
        Err(format!("line {line}: unsupported surface op {opcode}"))
    }
}

fn find_last_type(mods: &[String]) -> Option<PtxType> {
    mods.iter().rev().find_map(|m| PtxType::from_str(m))
}

fn find_space(mods: &[String]) -> Option<StateSpace> {
    for m in mods {
        match m.as_str() {
            "global" => return Some(StateSpace::Global),
            "shared" => return Some(StateSpace::Shared),
            "local" => return Some(StateSpace::Local),
            "param" => return Some(StateSpace::Param),
            "const" => return Some(StateSpace::Const),
            _ => {}
        }
    }
    None
}

fn format_int_lit(v: i128, ty: PtxType) -> String {
    let u = v as u64;
    match ty {
        PtxType::Pred => if v != 0 { "true".to_string() } else { "false".to_string() },
        PtxType::S8 => format!("((char){})", v as i8),
        PtxType::U8 | PtxType::B8 => format!("((uchar)0x{:02X}u)", u as u8),
        PtxType::S16 => format!("((short){})", v as i16),
        PtxType::U16 | PtxType::B16 | PtxType::F16 => format!("((ushort)0x{:04X}u)", u as u16),
        PtxType::S32 => {
            let iv = v as i32;
            if iv == i32::MIN { "(-2147483647 - 1)".to_string() } else { format!("{iv}") }
        }
        PtxType::U32 | PtxType::B32 | PtxType::F16x2 => format!("0x{:08X}u", u as u32),
        PtxType::F32 => format!("as_type<float>(0x{:08X}u)", u as u32),
        PtxType::S64 => {
            let iv = v as i64;
            if iv == i64::MIN { "(-9223372036854775807l - 1l)".to_string() } else { format!("{iv}l") }
        }
        _ => format!("0x{u:016X}ul"),
    }
}

fn cast_reg_val(msl: &str, reg_ty: PtxType, target_ty: PtxType) -> String {
    if reg_ty == target_ty || msl_reg_type(reg_ty) == msl_reg_type(target_ty) {
        return msl.to_string();
    }
    cast_expr_between(msl, reg_ty, target_ty)
}

fn cast_expr_from_u32_or_u64(expr: &str, is_64: bool, target_ty: PtxType) -> String {
    let src_ty = if is_64 { PtxType::U64 } else { PtxType::U32 };
    cast_expr_between(expr, src_ty, target_ty)
}

fn cast_expr_between(expr: &str, src_ty: PtxType, dst_ty: PtxType) -> String {
    let st = msl_reg_type(src_ty);
    let dt = msl_reg_type(dst_ty);
    if st == dt {
        return expr.to_string();
    }
    match (dt, st) {
        ("float", "uint") | ("float", "int") => format!("as_type<float>((uint)({expr}))"),
        ("uint", "float") => format!("as_type<uint>((float)({expr}))"),
        ("int", "float") => format!("as_type<int>((float)({expr}))"),
        ("float", "ulong") | ("float", "long") => format!("as_type<float>((uint)(ulong)({expr}))"),
        ("ulong", "float") => format!("((ulong)as_type<uint>((float)({expr})))"),
        ("long", "float") => format!("((long)(int)as_type<uint>((float)({expr})))"),
        ("bool", _) => format!("(({expr}) != 0)"),
        (_, "bool") => format!("(({dt})(({expr}) ? 1 : 0))"),
        _ => format!("(({dt})({expr}))"),
    }
}

fn stmt_pure_dest_regs(stmt: &Stmt) -> Option<Vec<String>> {
    let Stmt::Instr { guard: None, opcode, operands, .. } = stmt else {
        return None;
    };
    let op_base = opcode.split('.').next().unwrap_or(opcode);
    if matches!(
        op_base,
        "st" | "atom" | "red" | "bra" | "ret" | "exit" | "bar" | "barrier" | "membar"
            | "nanosleep" | "sust" | "trap" | "brkpt" | "pmevent" | "prefetch" | "prefetchu"
    ) {
        return None;
    }
    let first = operands.first()?;
    let mut dests = Vec::new();
    match first {
        Operand::Reg(r) => dests.push(r.clone()),
        Operand::Pair(a, b) => {
            if let Operand::Reg(ra) = a.as_ref() { dests.push(ra.clone()); } else { return None; }
            if let Operand::Reg(rb) = b.as_ref() { dests.push(rb.clone()); } else { return None; }
        }
        Operand::Vec(items) => {
            for it in items {
                if let Operand::Reg(ri) = it { dests.push(ri.clone()); } else { return None; }
            }
        }
        _ => return None,
    }
    let mut rhs_used = HashSet::new();
    for op in &operands[1..] {
        collect_regs_op(op, &mut rhs_used);
    }
    if dests.iter().any(|d| rhs_used.contains(d)) {
        return None;
    }
    Some(dests)
}

fn compute_def_before_use_set(nodes: &[Node]) -> HashSet<String> {
    let mut seen_read = HashSet::new();
    let mut def_before_use = HashSet::new();
    let mut tmp = HashSet::new();
    for n in nodes {
        match n {
            Node::Stmt(s) => {
                if let Some(dests) = stmt_pure_dest_regs(s) {
                    if let Stmt::Instr { operands, .. } = s {
                        tmp.clear();
                        for op in &operands[1..] {
                            collect_regs_op(op, &mut tmp);
                        }
                        for r in &tmp {
                            if !def_before_use.contains(r) {
                                seen_read.insert(r.clone());
                            }
                        }
                    }
                    for d in dests {
                        if !seen_read.contains(&d) {
                            def_before_use.insert(d);
                        }
                    }
                } else {
                    tmp.clear();
                    collect_used_regs_in_nodes(std::slice::from_ref(n), &mut tmp);
                    for r in &tmp {
                        if !def_before_use.contains(r) {
                            seen_read.insert(r.clone());
                        }
                    }
                }
            }
            Node::Return | Node::Break | Node::Continue | Node::SetBb(_) => {}
            _ => {
                tmp.clear();
                collect_used_regs_in_nodes(std::slice::from_ref(n), &mut tmp);
                for r in &tmp {
                    if !def_before_use.contains(r) {
                        seen_read.insert(r.clone());
                    }
                }
            }
        }
    }
    def_before_use
}

fn record_reg_use(
    reg_uses: &mut HashMap<String, (Option<usize>, bool, bool)>,
    r: String,
    sc: Option<usize>,
    lp: bool,
) {
    reg_uses
        .entry(r)
        .and_modify(|e| {
            if e.0 != sc {
                e.1 = true;
            }
            if lp {
                e.2 = true;
            }
        })
        .or_insert((sc, false, lp));
}

fn gather_reg_uses<'a>(
    nodes: &'a [Node],
    cur_scope: Option<usize>,
    in_loop: bool,
    reg_uses: &mut HashMap<String, (Option<usize>, bool, bool)>,
    scope_bodies: &mut HashMap<usize, &'a [Node]>,
) {
    let mut tmp = HashSet::new();
    for n in nodes {
        match n {
            Node::Stmt(_) | Node::Return | Node::Break | Node::Continue | Node::SetBb(_) => {
                tmp.clear();
                collect_used_regs_in_nodes(std::slice::from_ref(n), &mut tmp);
                for r in tmp.drain() {
                    record_reg_use(reg_uses, r, cur_scope, in_loop);
                }
            }
            Node::If { pred_reg, then_body, .. } => {
                record_reg_use(reg_uses, pred_reg.clone(), cur_scope, in_loop);
                gather_reg_uses(then_body, cur_scope, in_loop, reg_uses, scope_bodies);
            }
            Node::IfElse { pred_reg, then_body, else_body, .. } => {
                record_reg_use(reg_uses, pred_reg.clone(), cur_scope, in_loop);
                gather_reg_uses(then_body, cur_scope, in_loop, reg_uses, scope_bodies);
                gather_reg_uses(else_body, cur_scope, in_loop, reg_uses, scope_bodies);
            }
            Node::DoWhile { body, pred_reg, .. } => {
                record_reg_use(reg_uses, pred_reg.clone(), cur_scope, true);
                gather_reg_uses(body, cur_scope, true, reg_uses, scope_bodies);
            }
            Node::Loop { body } => {
                gather_reg_uses(body, cur_scope, true, reg_uses, scope_bodies);
            }
            Node::IfBb { scope_id, body, .. } => {
                scope_bodies.insert(*scope_id, body.as_slice());
                gather_reg_uses(body, Some(*scope_id), in_loop, reg_uses, scope_bodies);
            }
            Node::SwitchLoop { blocks, .. } => {
                for bb in blocks {
                    tmp.clear();
                    collect_used_regs_in_nodes(&bb.body, &mut tmp);
                    if let TermKind::CondBranch { pred_reg, .. } = &bb.term {
                        tmp.insert(pred_reg.clone());
                    }
                    for r in tmp.drain() {
                        record_reg_use(reg_uses, r, None, true);
                    }
                }
            }
        }
    }
}

fn partition_reg_scopes(
    cfg: &FunctionCfg,
) -> (HashSet<String>, HashMap<usize, HashSet<String>>) {
    let mut reg_uses: HashMap<String, (Option<usize>, bool, bool)> = HashMap::new();
    let mut scope_bodies: HashMap<usize, &[Node]> = HashMap::new();
    gather_reg_uses(&cfg.nodes, None, false, &mut reg_uses, &mut scope_bodies);

    let mut def_cache: HashMap<usize, HashSet<String>> = HashMap::new();
    let mut fn_scope = HashSet::new();
    let mut bb_scope: HashMap<usize, HashSet<String>> = HashMap::new();
    for (r, (first_sc, multi_sc, any_loop)) in reg_uses {
        if !multi_sc {
            if let Some(sid) = first_sc {
                if !any_loop {
                    bb_scope.entry(sid).or_default().insert(r);
                    continue;
                }
                let defs = def_cache
                    .entry(sid)
                    .or_insert_with(|| compute_def_before_use_set(scope_bodies[&sid]));
                if defs.contains(&r) {
                    bb_scope.entry(sid).or_default().insert(r);
                    continue;
                }
            }
        }
        fn_scope.insert(r);
    }
    (fn_scope, bb_scope)
}

fn compute_max_local_stack(
    module: &PtxModule,
    mod_layout: &ModuleLayout,
    func: &FunctionDef,
    visiting: &mut HashSet<String>,
) -> u32 {
    let fidx = mod_layout.func_map[&func.name];
    let own = mod_layout.func_own_frames[fidx].own_frame_total;

    let mut max_child = 0u32;
    for s in &func.stmts {
        if let Stmt::Call { callee, .. } = s {
            if callee == "vprintf" { continue; }
            if let Some(&idx) = mod_layout.func_map.get(callee) {
                if visiting.insert(callee.clone()) {
                    let c = compute_max_local_stack(module, mod_layout, &module.functions[idx], visiting);
                    max_child = max_child.max(c);
                    visiting.remove(callee);
                }
            }
        }
    }
    own + max_child
}

pub fn compile_module(module: &PtxModule) -> CompiledModule {
    let mod_layout = build_module_layout(module);
    let has_vft = !mod_layout.vis_func_indices.is_empty();
    let extern_syms: HashSet<String> = module.extern_shared.iter().map(|e| e.name.clone()).collect();
    let mut msl = String::with_capacity(64 * 1024);
    msl.push_str(MSL_HEADER);
    msl.push_str(MSL_SOFT_FP64_HELPERS);
    msl.push_str(MSL_PREAMBLE_HEAD);
    if has_vft {
        msl.push_str(MSL_PTX_CTX_WITH_VFT);
    } else {
        msl.push_str(MSL_PTX_CTX_NO_VFT);
    }
    msl.push_str(MSL_PREAMBLE);
    msl.push('\n');

    let mut kernels = Vec::new();
    let mut all_ok = true;
    let mut first_err: Option<String> = None;

    // Emit `.func` definitions as standalone `[[visible]]` binary-linkable functions
    for f in &module.functions {
        if f.is_entry || !f.has_body { continue; }
        let fn_msl = format!("_fn_{}", sanitize_ident(&f.name));
        let sig = format!("[[visible]] void {fn_msl}(thread _PtxCtx& _ptx_ctx, device uchar* _call_frame)");
        let mut body_buf = String::new();
        match emit_function_body(module, &mod_layout, &extern_syms, f, &sig, has_vft, &mut body_buf) {
            Ok(_) => msl.push_str(&body_buf),
            Err(e) => {
                all_ok = false;
                if first_err.is_none() {
                    first_err = Some(format!("func '{}': {e}", f.name));
                }
            }
        }
    }

    // Emit `.entry` kernel functions
    for f in &module.functions {
        if !f.is_entry { continue; }
        let msl_name = sanitize_ident(&f.name);
        let mut body_buf = String::new();
        match emit_function_body(module, &mod_layout, &extern_syms, f, "", has_vft, &mut body_buf) {
            Ok(kinfo) => {
                msl.push_str(&body_buf);
                kernels.push(kinfo);
            }
            Err(e) => {
                all_ok = false;
                if first_err.is_none() {
                    first_err = Some(format!("kernel '{}': {e}", f.name));
                }
                kernels.push(CompiledKernel {
                    name: f.name.clone(),
                    msl_name,
                    param_total_bytes: 0,
                    params: Vec::new(),
                    static_shared_bytes: 0,
                    spilled_shared_bytes: 0,
                    local_bytes: 0,
                    max_threads_per_block: f.maxntid.map(|d| d[0] * d[1] * d[2]).unwrap_or(1024),
                    uses_dyn_shared: false,
                    uses_surfaces: false,
                    uses_locks: false,
                    compile_ok: false,
                    error_message: Some(e),
                });
            }
        }
    }

    CompiledModule {
        ok: all_ok,
        msl_source: msl,
        error_message: first_err,
        ptx_version_major: module.version_major,
        ptx_version_minor: module.version_minor,
        sm_arch: module.sm_arch,
        module_data_bytes: mod_layout.data_init.len() as u64,
        module_data_init: mod_layout.data_init,
        symbols: mod_layout.symbols,
        kernels,
    }
}

fn emit_function_body(
    module: &PtxModule,
    mod_layout: &ModuleLayout,
    extern_syms: &HashSet<String>,
    f: &FunctionDef,
    func_sig: &str,
    has_vft: bool,
    out: &mut String,
) -> Result<CompiledKernel, String> {
    let mut aux_visiting = HashSet::new();
    aux_visiting.insert(f.name.clone());
    let aux_flags = compute_func_aux_flags(module, &mod_layout.func_map, extern_syms, f, &mut aux_visiting);

    let (mut ctx, compiled_params, param_total_bytes) = FuncEmitCtx::new(module, mod_layout, f, aux_flags)?;
    let cfg = build_cfg(&f.stmts)?;
    let (fn_regs, bb_regs) = if !cfg.needs_bb {
        let mut s = HashSet::new();
        collect_used_regs_in_nodes(&cfg.nodes, &mut s);
        (s, HashMap::new())
    } else {
        partition_reg_scopes(&cfg)
    };

    let mut visiting = HashSet::new();
    visiting.insert(f.name.clone());
    let max_local_bytes = compute_max_local_stack(module, mod_layout, f, &mut visiting);
    let max_threads = f.maxntid.map(|d| d[0] * d[1] * d[2]).unwrap_or(1024).min(1024);

    // Emit function prologue statements and instructions first so ctx.uses_* flags are finalized before header
    let mut inst_buf = String::with_capacity(4096);

    if !f.is_entry {
        let frame_layout = compute_fn_frame_layout(f);
        let _ = writeln!(inst_buf, "    (void)_call_frame;");
        let _ = writeln!(
            inst_buf,
            "    device uchar* _fn_params_buf = _ptx_ctx.lmem + _ptx_ctx.lmem_base + {}u; (void)_fn_params_buf;",
            ctx.own_frame.fn_params_off
        );
        for &(p_off, p_sz) in &frame_layout.param_offsets {
            if p_sz > 0 {
                let mut copy_stmt = String::new();
                emit_dev_copy(
                    &format!("(_fn_params_buf + {p_off}u)"),
                    &format!("(_call_frame + {p_off}u)"),
                    p_sz,
                    &mut copy_stmt,
                );
                let _ = writeln!(inst_buf, "    {copy_stmt}");
            }
        }
        for (ri, &(r_off, _)) in frame_layout.ret_offsets.iter().enumerate() {
            let _ = writeln!(
                inst_buf,
                "    device uchar* _ret_{ri} = _call_frame + {r_off}u; (void)_ret_{ri};"
            );
        }
    }
    if ctx.own_frame.cparams_bytes > 0 {
        let _ = writeln!(
            inst_buf,
            "    device uchar* _cparams = _ptx_ctx.lmem + _ptx_ctx.lmem_base + {}u; (void)_cparams;",
            ctx.own_frame.cparams_off
        );
    } else {
        let _ = writeln!(inst_buf, "    device uchar* _cparams = _ptx_ctx.lmem; (void)_cparams;");
    }
    let _ = writeln!(inst_buf, "    uint _ptx_clock_ctr = 0u; (void)_ptx_clock_ctr;");

    for r in &f.regs {
        if !fn_regs.contains(&r.name) {
            continue;
        }
        let rt = msl_reg_type(r.ptx_type);
        let init = if r.ptx_type == PtxType::Pred { "false" } else { "0" };
        let _ = writeln!(inst_buf, "    {rt} {} = {init};", r.msl_name);
    }

    if cfg.needs_bb {
        let _ = writeln!(inst_buf, "    uint _bb = 0u; (void)_bb;");
    }
    ctx.emit_nodes(&cfg.nodes, &bb_regs, &mut inst_buf, "    ")?;

    let mut body = String::with_capacity(inst_buf.len() + 1024);
    if f.is_entry {
        let msl_name = sanitize_ident(&f.name);
        let vft_param = if has_vft {
            "\tvisible_function_table<void(thread _PtxCtx&, device uchar*)> _ptx_vft [[buffer(6)]],\n"
        } else {
            ""
        };
        let dyn_param = if ctx.uses_dyn_shared {
            "\tthreadgroup uchar* _ptx_dyn_smem [[threadgroup(0)]],\n"
        } else {
            ""
        };
        let _ = writeln!(
            body,
            "kernel void {msl_name}(\n\
             \tconstant uchar* _ptx_params [[buffer(0)]],\n\
             \tdevice uchar* _ptx_consts [[buffer(1)]],\n\
             \tdevice const BsSurfaceDesc* _ptx_surfaces [[buffer(2)]],\n\
             \tdevice atomic_uint* _ptx_locks [[buffer(3)]],\n\
             \tdevice uchar* _ptx_spill_smem [[buffer(4)]],\n\
             \tdevice uchar* _ptx_lmem_pool [[buffer(5)]],\n\
             {vft_param}\
             {dyn_param}\
             \tuint3 _ptx_tid [[thread_position_in_threadgroup]],\n\
             \tuint3 _ptx_ntid [[threads_per_threadgroup]],\n\
             \tuint3 _ptx_ctaid [[threadgroup_position_in_grid]],\n\
             \tuint3 _ptx_nctaid [[threadgroups_per_grid]],\n\
             \tuint _ptx_lid [[thread_index_in_threadgroup]],\n\
             \tuint _ptx_laneid [[thread_index_in_simdgroup]],\n\
             \tuint _ptx_warpid [[simdgroup_index_in_threadgroup]]) {{"
        );
        let has_hw_static_smem = !ctx.spilled_smem;
        let static_ptr_arg = if has_hw_static_smem {
            let smem_sz = ctx.total_static_shared_bytes.max(16);
            let _ = writeln!(body, "    alignas(16) threadgroup uchar _ptx_static_smem[{smem_sz}];");
            "_ptx_static_smem"
        } else {
            let _ = writeln!(body, "    alignas(16) threadgroup uchar _ptx_dummy_tg[16];");
            "_ptx_dummy_tg"
        };
        let spill_ptr_arg = if ctx.spilled_smem {
            let _ = writeln!(
                body,
                "    device uchar* _ptx_cta_spill = _ptx_spill_smem + (ulong)(_ptx_ctaid.x + _ptx_nctaid.x * (_ptx_ctaid.y + _ptx_nctaid.y * _ptx_ctaid.z)) * {}ul;",
                ctx.spilled_shared_bytes
            );
            "_ptx_cta_spill"
        } else {
            "_ptx_spill_smem"
        };
        if ctx.uses_bar_red {
            let _ = writeln!(body, "    threadgroup atomic_uint _ptx_bar_red_slot;");
        }
        if ctx.uses_smem_lock {
            let _ = writeln!(body, "    threadgroup atomic_uint _ptx_smem_lock;");
        }
        if ctx.uses_bar_red || ctx.uses_smem_lock {
            let mut inits = Vec::new();
            if ctx.uses_bar_red {
                inits.push("atomic_store_explicit(&_ptx_bar_red_slot, 0u, memory_order_relaxed);");
            }
            if ctx.uses_smem_lock {
                inits.push("atomic_store_explicit(&_ptx_smem_lock, 0u, memory_order_relaxed);");
            }
            let _ = writeln!(body, "    if (_ptx_lid == 0u) {{ {} }}", inits.join(" "));
        }
        if max_local_bytes > 0 {
            let _ = writeln!(
                body,
                "    ulong _ptx_gtid = ((ulong)(_ptx_ctaid.x + _ptx_nctaid.x * (_ptx_ctaid.y + _ptx_nctaid.y * _ptx_ctaid.z))) * ((ulong)(_ptx_ntid.x * _ptx_ntid.y * _ptx_ntid.z)) + (ulong)_ptx_lid;"
            );
            let _ = writeln!(
                body,
                "    device uchar* _ptx_lmem = _ptx_lmem_pool + _ptx_gtid * {}ul;",
                max_local_bytes
            );
        } else {
            let _ = writeln!(body, "    device uchar* _ptx_lmem = _ptx_lmem_pool;");
        }
        let dyn_ptr_arg = if ctx.uses_dyn_shared { "_ptx_dyn_smem" } else { static_ptr_arg };
        let bar_red_arg = if ctx.uses_bar_red {
            "&_ptx_bar_red_slot".to_string()
        } else {
            format!("(threadgroup atomic_uint*){static_ptr_arg}")
        };
        let smem_lock_arg = if ctx.uses_smem_lock {
            "&_ptx_smem_lock".to_string()
        } else {
            format!("(threadgroup atomic_uint*){static_ptr_arg}")
        };
        let is_spilled_lit = if ctx.spilled_smem { "true" } else { "false" };
        let vft_arg = if has_vft { "_ptx_vft, " } else { "" };
        let _ = writeln!(
            body,
            "    _PtxCtx _ptx_ctx = {{ _ptx_params, _ptx_consts, _ptx_surfaces, _ptx_locks, {static_ptr_arg}, {dyn_ptr_arg}, {spill_ptr_arg}, {bar_red_arg}, {smem_lock_arg}, _ptx_lmem, {vft_arg}0u, _ptx_tid, _ptx_ntid, _ptx_ctaid, _ptx_nctaid, _ptx_lid, _ptx_laneid, _ptx_warpid, {is_spilled_lit} }};"
        );
    } else {
        let _ = writeln!(body, "{func_sig} {{");
    }

    body.push_str(&inst_buf);
    body.push_str("}\n\n");
    out.push_str(&body);

    Ok(CompiledKernel {
        name: f.name.clone(),
        msl_name: sanitize_ident(&f.name),
        param_total_bytes,
        params: compiled_params,
        static_shared_bytes: ctx.total_static_shared_bytes,
        spilled_shared_bytes: ctx.spilled_shared_bytes,
        local_bytes: max_local_bytes,
        max_threads_per_block: max_threads,
        uses_dyn_shared: ctx.uses_dyn_shared,
        uses_surfaces: ctx.uses_surfaces,
        uses_locks: ctx.uses_locks,
        compile_ok: true,
        error_message: None,
    })
}
