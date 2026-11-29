use ptx2msl::{compile_ptx_to_msl, parse_ptx};

#[test]
fn test_straight_line_and_soft_fp64() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64

.visible .entry vec_fma_f64(
    .param .u64 p_a,
    .param .u64 p_b,
    .param .u64 p_out,
    .param .u32 p_n
)
{
    .reg .pred %p<2>;
    .reg .b32 %r<5>;
    .reg .b64 %rd<8>;
    .reg .f64 %fd<5>;

    ld.param.u64 %rd0, [p_a];
    ld.param.u64 %rd1, [p_b];
    ld.param.u64 %rd2, [p_out];
    ld.param.u32 %r0, [p_n];
    mov.u32 %r1, %ctaid.x;
    mov.u32 %r2, %ntid.x;
    mov.u32 %r3, %tid.x;
    mad.lo.s32 %r4, %r1, %r2, %r3;
    setp.ge.u32 %p0, %r4, %r0;
    @%p0 bra $L_done;
    mul.wide.u32 %rd3, %r4, 8;
    add.s64 %rd4, %rd0, %rd3;
    add.s64 %rd5, %rd1, %rd3;
    add.s64 %rd6, %rd2, %rd3;
    ld.global.f64 %fd0, [%rd4];
    ld.global.f64 %fd1, [%rd5];
    fma.rn.f64 %fd2, %fd0, %fd1, 0d3FF0000000000000;
    sqrt.rn.f64 %fd3, %fd2;
    st.global.f64 [%rd6], %fd3;
$L_done:
    ret;
}
"#;
    let res = compile_ptx_to_msl(ptx).expect("should compile");
    assert!(res.msl_source.contains("_f64_fma"));
    assert!(res.msl_source.contains("_f64_sqrt"));
    assert!(!res.msl_source.contains("goto "));
    assert_eq!(res.kernels.len(), 1);
    assert_eq!(res.kernels[0].param_total_bytes, 32);
}

#[test]
fn test_generic_ptr_cvta_isspacep_and_shared_limit() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64

.visible .entry gen_ptr_test(.param .u64 out_ptr) {
    .shared .align 16 .b8 smem[256];
    .local .align 8 .b8 lmem[64];
    .reg .pred %p<3>;
    .reg .b32 %r<4>;
    .reg .b64 %rd<6>;

    ld.param.u64 %rd0, [out_ptr];
    mov.u64 %rd1, smem;
    cvta.to.shared.u64 %rd2, %rd1;
    isspacep.shared %p0, %rd2;
    mov.u64 %rd3, lmem;
    cvta.to.local.u64 %rd4, %rd3;
    isspacep.local %p1, %rd4;
    mov.u32 %r0, 42;
    st.u32 [%rd2+4], %r0;
    ld.u32 %r1, [%rd2+4];
    st.u32 [%rd4+8], %r1;
    ld.u32 %r2, [%rd4+8];
    selp.u32 %r3, %r2, 0, %p0;
    @%p1 st.global.u32 [%rd0], %r3;
    ret;
}
"#;
    let res = compile_ptx_to_msl(ptx).expect("should compile");
    assert!(res.msl_source.contains("_ptx_st_generic"));
    assert!(res.msl_source.contains("_ptx_ld_generic"));

    let exact_32k = r#"
.version 8.4
.target sm_86
.address_size 64
.visible .entry exact_32k_smem() {
    .shared .align 16 .b8 fit[32768];
    .reg .u32 %r0;
    mov.u32 %r0, 1;
    st.shared.u32 [fit], %r0;
    ret;
}
"#;
    let res_32k = compile_ptx_to_msl(exact_32k).expect("exact 32KB should fit in SRAM");
    assert_eq!(res_32k.kernels[0].static_shared_bytes, 32768);
    assert_eq!(res_32k.kernels[0].spilled_shared_bytes, 0);
    assert!(res_32k.msl_source.contains("_ptx_static_smem[32768]"));

    let big_smem = r#"
.version 8.4
.target sm_86
.address_size 64
.visible .entry spill_big_smem(.param .u64 out_ptr) {
    .shared .align 16 .b8 big[40960];
    .reg .u32 %r<2>;
    .reg .u64 %rd<2>;
    ld.param.u64 %rd0, [out_ptr];
    mov.u32 %r0, 123;
    st.shared.u32 [big+40000], %r0;
    bar.sync 0;
    ld.shared.u32 %r1, [big+40000];
    st.global.u32 [%rd0], %r1;
    ret;
}
"#;
    let res_spill = compile_ptx_to_msl(big_smem).expect("40KB shared should spill to device buffer");
    assert_eq!(res_spill.kernels[0].static_shared_bytes, 40960);
    assert_eq!(res_spill.kernels[0].spilled_shared_bytes, 40960);
    assert!(res_spill.msl_source.contains("_ptx_cta_spill"));
    assert!(res_spill.msl_source.contains("_ptx_st_shared_spilled"));
    assert!(res_spill.msl_source.contains("mem_device_and_threadgroup"));
}

#[test]
fn test_inline_scope_shfl_lop3_prmt_atom64_func() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64

.func (.param .b32 func_retval0) helper_add(.param .b32 a, .param .b32 b) {
    .reg .b32 %r<4>;
    ld.param.u32 %r0, [a];
    ld.param.u32 %r1, [b];
    add.s32 %r2, %r0, %r1;
    st.param.u32 [func_retval0], %r2;
    ret;
}

.visible .entry complex_ops(.param .u64 out_u64, .param .u32 x) {
    .reg .pred %p<2>;
    .reg .b32 %r<8>;
    .reg .b64 %rd<4>;

    ld.param.u64 %rd0, [out_u64];
    ld.param.u32 %r0, [x];
    {
        .reg .s32 r0;
        .reg .pred p;
        shfl.sync.up.b32 r0|p, %r0, 1, 0, 0xFFFFFFFF;
        @p add.s32 r0, r0, %r0;
        mov.s32 %r1, r0;
    }
    lop3.b32 %r2, %r0, %r1, 0xFF, 0x96;
    prmt.b32 %r3, %r2, %r1, 0x3210;
    {
        .param .b32 param0;
        .param .b32 param1;
        .param .b32 retval0;
        st.param.b32 [param0+0], %r3;
        st.param.b32 [param1+0], 7;
        call.uni (retval0), helper_add, (param0, param1);
        ld.param.b32 %r4, [retval0+0];
    }
    {
        .param .b32 param0;
        .param .b32 param1;
        .param .b32 retval0;
        st.param.b32 [param0+0], %r4;
        st.param.b32 [param1+0], 9;
        call.uni (retval0), helper_add, (param0, param1);
        ld.param.b32 %r5, [retval0+0];
    }
    cvt.u64.u32 %rd1, %r5;
    atom.global.cas.b64 %rd2, [%rd0], 0, %rd1;
    ret;
}
"#;
    let res = compile_ptx_to_msl(ptx).expect("should compile");
    assert!(res.msl_source.contains("_ptx_lop3"));
    assert!(res.msl_source.contains("_ptx_prmt"));
    assert!(res.msl_source.contains("_ptx_shfl_u32"));
    assert!(res.msl_source.contains("_ptx_atom64_dev"));
    assert!(res.msl_source.contains("[[visible]] void _fn_helper_add"));
    assert!(res.msl_source.contains("visible_function_table<void(thread _PtxCtx&, device uchar*)> _ptx_vft [[buffer(6)]]"));
    assert!(res.msl_source.contains("device uchar* _ptx_lmem_pool [[buffer(5)]]"));
    assert!(res.msl_source.contains("device uchar* _cparams = _ptx_ctx.lmem"));
    assert!(res.kernels[0].uses_locks);
}

#[test]
fn test_unsupported_instruction_fails_explicitly() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64
.visible .entry bad_k() {
    .reg .b32 %r0;
    wmma.load.a.sync.aligned.m16n16k16.global.row.f16 {%r0}, [0];
    ret;
}
"#;
    let parsed = parse_ptx(ptx).expect("parses");
    let compiled = ptx2msl::compile_module(&parsed);
    assert!(!compiled.ok);
    assert!(compiled.error_message.unwrap().contains("unsupported PTX instruction"));
}

#[test]
fn test_volatile_acquire_release_and_nanosleep_coherency() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64

.visible .entry coherency_ops(.param .u64 ptr) {
    .shared .align 4 .b8 smem[16];
    .reg .b32 %r<4>;
    .reg .b64 %rd<4>;

    ld.param.u64 %rd0, [ptr];
    ld.volatile.u32 %r0, [%rd0];
    ld.volatile.u64 %rd1, [%rd0+8];
    st.volatile.u32 [%rd0+16], %r0;
    st.volatile.u64 [%rd0+24], %rd1;
    ld.global.acquire.gpu.u32 %r1, [%rd0+32];
    st.global.release.gpu.u32 [%rd0+40], %r1;
    nanosleep.u32 64;
    ld.shared.acquire.cta.u32 %r2, [smem];
    st.shared.release.cta.u32 [smem+4], %r2;
    ret;
}
"#;
    let res = compile_ptx_to_msl(ptx).expect("should compile");
    let msl = &res.msl_source;

    // Preamble volatile device helpers use device-coherent 32-bit atomics with unaligned fallback
    assert!(msl.contains("atomic_load_explicit((device atomic_uint*)(ulong)p, memory_order_relaxed)"));
    assert!(msl.contains("atomic_store_explicit((device atomic_uint*)(ulong)p, v, memory_order_relaxed)"));
    assert!(msl.contains("atomic_load_explicit((device atomic_uint*)(ulong)(p + 4), memory_order_relaxed)"));
    assert!(msl.contains("atomic_store_explicit((device atomic_uint*)(ulong)(p + 4), _u.y, memory_order_relaxed)"));
    assert!(!msl.contains("atomic_thread_fence(mem_flags::mem_device, memory_order_relaxed"));

    let k_pos = msl.find("kernel void coherency_ops").expect("kernel emitted");
    let k_body = &msl[k_pos..];

    // Generic volatile u32/u64 loads & stores dispatch to device atomic helpers when tag == 0
    assert!(k_body.contains("((_la >> 56) == 0ul)"));
    assert!(k_body.contains("if ((_sa >> 56) == 0ul)"));
    assert!(k_body.contains("_ptx_ld_volatile_dev_u32"));
    assert!(k_body.contains("_ptx_ld_volatile_dev_u64"));
    assert!(k_body.contains("_ptx_st_volatile_dev_u32"));
    assert!(k_body.contains("_ptx_st_volatile_dev_u64"));

    let dev_fence = "atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);";
    let tg_fence = "atomic_thread_fence(mem_flags::mem_device_and_threadgroup, memory_order_seq_cst, thread_scope_threadgroup);";

    // ld.global.acquire.gpu.u32 [%rd0+32]: load before seq_cst device fence
    let acq_off = k_body.find("32ul").expect("acquire offset");
    let acq_block_start = k_body[..acq_off].rfind('{').expect("acq block start");
    let acq_block_end = acq_off + k_body[acq_off..].find('}').expect("acq block end");
    let acq_block = &k_body[acq_block_start..=acq_block_end];
    let acq_ld_pos = acq_block.find("_ptx_ld_volatile_dev_u32").expect("acq load");
    let acq_fence_pos = acq_block.find(dev_fence).expect("acq seq_cst fence");
    assert!(acq_ld_pos < acq_fence_pos, "acquire fence must come after load: {acq_block}");

    // st.global.release.gpu.u32 [%rd0+40]: seq_cst device fence before store
    let rel_off = k_body.find("40ul").expect("release offset");
    let rel_block_start = k_body[..rel_off].rfind('{').expect("rel block start");
    let rel_block_end = rel_off + k_body[rel_off..].find('}').expect("rel block end");
    let rel_block = &k_body[rel_block_start..=rel_block_end];
    let rel_fence_pos = rel_block.find(dev_fence).expect("rel seq_cst fence");
    let rel_st_pos = rel_block.find("_ptx_st_volatile_dev_u32").expect("rel store");
    assert!(rel_fence_pos < rel_st_pos, "release fence must come before store: {rel_block}");

    // nanosleep.u32 emits seq_cst device fence after the release store block
    let after_rel = &k_body[rel_block_end + 1..];
    let nano_fence_pos = after_rel.find(dev_fence).expect("nanosleep seq_cst fence");

    // Shared acquire/release fences wrap volatile threadgroup accesses in order
    let smem_acq_fence_pos = after_rel.find(tg_fence).expect("shared acquire fence");
    assert!(nano_fence_pos < smem_acq_fence_pos);
    let smem_acq_slice = &after_rel[nano_fence_pos..smem_acq_fence_pos];
    assert!(smem_acq_slice.contains("*(volatile threadgroup uint*)"));

    let after_smem_acq = &after_rel[smem_acq_fence_pos + tg_fence.len()..];
    let smem_rel_fence_pos = after_smem_acq.find(tg_fence).expect("shared release fence");
    let after_smem_rel_fence = &after_smem_acq[smem_rel_fence_pos + tg_fence.len()..];
    assert!(after_smem_rel_fence.contains("*(volatile threadgroup uint*)"));
}

#[test]
fn test_volatile_v2_u32_and_strong_atom32_cas() {
    let ptx = r#"
.version 8.4
.target sm_86
.address_size 64

.visible .entry cub_tile_and_cas(.param .u64 ptr) {
    .reg .u32 %r<6>;
    .reg .u64 %rd<2>;

    ld.param.u64 %rd0, [ptr];
    ld.volatile.global.v2.u32 {%r0, %r1}, [%rd0];
    st.volatile.global.v2.u32 [%rd0+8], {%r0, %r1};
    ld.volatile.v2.u32 {%r2, %r3}, [%rd0+16];
    st.volatile.v2.u32 [%rd0+24], {%r2, %r3};
    atom.global.cas.b32 %r4, [%rd0+32], %r0, %r1;
    ret;
}
"#;
    let res = compile_ptx_to_msl(ptx).expect("should compile");
    let msl = &res.msl_source;
    assert_eq!(res.kernels.len(), 1);
    assert!(res.kernels[0].uses_locks, "64-bit volatile v2.u32 uses striped lock table");

    // 32-bit CAS retries weak compare-exchange on spurious failure (exp == v1) in both dev and tg helpers
    assert_eq!(
        msl.matches("while (!atomic_compare_exchange_weak_explicit(au, &exp, v2, memory_order_relaxed, memory_order_relaxed) && exp == v1) {}").count(),
        2
    );

    // 64-bit volatile helpers serialize 8-byte aligned accesses via ctx.locks and store high word first on 4-byte fallback
    let st64_start = msl.find("inline void _ptx_st_volatile_dev_u64").expect("st64 helper");
    let st64_end = msl[st64_start..].find("// 32-bit atomics").expect("st64 end") + st64_start;
    let st64_body = &msl[st64_start..st64_end];
    assert!(st64_body.contains("ctx.locks[h]"));
    let hi_pos = st64_body.find("(p + 4), _u.y").expect("hi store");
    let lo_pos = st64_body.find("p, _u.x").expect("lo store");
    assert!(hi_pos < lo_pos, "4-byte fallback must store high word before low word");

    let k_pos = msl.find("kernel void cub_tile_and_cas").expect("kernel");
    let k_body = &msl[k_pos..];
    assert_eq!(k_body.matches("_ptx_ld_volatile_dev_u64(_ptx_ctx").count(), 2);
    assert_eq!(k_body.matches("_ptx_st_volatile_dev_u64(_ptx_ctx").count(), 2);
}
