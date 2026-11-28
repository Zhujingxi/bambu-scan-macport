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
