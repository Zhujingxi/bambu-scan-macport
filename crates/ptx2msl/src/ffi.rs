use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::ptr;

use crate::emit::{compile_module, CompiledModule};
use crate::parser::parse_ptx;

#[repr(C)]
pub struct PtxParamInfo {
    pub offset: u32,
    pub size_bytes: u32,
    pub align_bytes: u32,
    pub is_pointer: u32,
}

#[repr(C)]
pub struct PtxKernelInfo {
    pub name: *mut c_char,
    pub msl_name: *mut c_char,
    pub param_total_bytes: u32,
    pub param_count: u32,
    pub params: *mut PtxParamInfo,
    pub static_shared_bytes: u32,
    pub spilled_shared_bytes: u32,
    pub local_bytes: u32,
    pub max_threads_per_block: u32,
    pub uses_dyn_shared: u32,
    pub uses_surfaces: u32,
    pub uses_locks: u32,
    pub compile_ok: u32,
    pub error_message: *mut c_char,
}

#[repr(C)]
pub struct PtxSymbolInfo {
    pub name: *mut c_char,
    pub offset: u64,
    pub size_bytes: u64,
    pub space: u32,
    pub reserved: u32,
}

#[repr(C)]
pub struct PtxModuleResult {
    pub ok: i32,
    pub msl_source: *mut c_char,
    pub msl_source_len: usize,
    pub error_message: *mut c_char,
    pub ptx_version_major: u32,
    pub ptx_version_minor: u32,
    pub sm_arch: u32,
    pub reserved: u32,
    pub module_data_bytes: u64,
    pub module_data_init: *mut u8,
    pub symbol_count: u32,
    pub symbols: *mut PtxSymbolInfo,
    pub kernel_count: u32,
    pub kernels: *mut PtxKernelInfo,
}

fn to_c_str(s: &str) -> *mut c_char {
    let clean: String = s.chars().map(|c| if c == '\0' { ' ' } else { c }).collect();
    CString::new(clean).map(|c| c.into_raw()).unwrap_or(ptr::null_mut())
}

fn opt_to_c_str(s: &Option<String>) -> *mut c_char {
    match s {
        Some(v) => to_c_str(v),
        None => ptr::null_mut(),
    }
}

fn leak_vec<T>(mut v: Vec<T>) -> (*mut T, u32) {
    let len = v.len() as u32;
    if v.is_empty() {
        return (ptr::null_mut(), 0);
    }
    v.shrink_to_fit();
    let ptr = v.as_mut_ptr();
    std::mem::forget(v);
    (ptr, len)
}

fn make_error_result(err: String) -> *mut PtxModuleResult {
    Box::into_raw(Box::new(PtxModuleResult {
        ok: 0,
        msl_source: ptr::null_mut(),
        msl_source_len: 0,
        error_message: to_c_str(&err),
        ptx_version_major: 0,
        ptx_version_minor: 0,
        sm_arch: 0,
        reserved: 0,
        module_data_bytes: 0,
        module_data_init: ptr::null_mut(),
        symbol_count: 0,
        symbols: ptr::null_mut(),
        kernel_count: 0,
        kernels: ptr::null_mut(),
    }))
}

fn compiled_to_c(c: CompiledModule) -> *mut PtxModuleResult {
    let msl_len = c.msl_source.len();
    let msl_ptr = to_c_str(&c.msl_source);

    let mut data_bytes = c.module_data_init;
    let data_len = data_bytes.len() as u64;
    let data_ptr = if data_bytes.is_empty() {
        ptr::null_mut()
    } else {
        data_bytes.shrink_to_fit();
        let p = data_bytes.as_mut_ptr();
        std::mem::forget(data_bytes);
        p
    };

    let c_syms: Vec<PtxSymbolInfo> = c
        .symbols
        .into_iter()
        .map(|s| PtxSymbolInfo {
            name: to_c_str(&s.name),
            offset: s.offset,
            size_bytes: s.size_bytes,
            space: s.space,
            reserved: 0,
        })
        .collect();
    let (syms_ptr, sym_cnt) = leak_vec(c_syms);

    let c_kernels: Vec<PtxKernelInfo> = c
        .kernels
        .into_iter()
        .map(|k| {
            let c_params: Vec<PtxParamInfo> = k
                .params
                .into_iter()
                .map(|p| PtxParamInfo {
                    offset: p.offset,
                    size_bytes: p.size_bytes,
                    align_bytes: p.align_bytes,
                    is_pointer: if p.is_pointer { 1 } else { 0 },
                })
                .collect();
            let (p_ptr, p_cnt) = leak_vec(c_params);
            PtxKernelInfo {
                name: to_c_str(&k.name),
                msl_name: to_c_str(&k.msl_name),
                param_total_bytes: k.param_total_bytes,
                param_count: p_cnt,
                params: p_ptr,
                static_shared_bytes: k.static_shared_bytes,
                spilled_shared_bytes: k.spilled_shared_bytes,
                local_bytes: k.local_bytes,
                max_threads_per_block: k.max_threads_per_block,
                uses_dyn_shared: if k.uses_dyn_shared { 1 } else { 0 },
                uses_surfaces: if k.uses_surfaces { 1 } else { 0 },
                uses_locks: if k.uses_locks { 1 } else { 0 },
                compile_ok: if k.compile_ok { 1 } else { 0 },
                error_message: opt_to_c_str(&k.error_message),
            }
        })
        .collect();
    let (kern_ptr, kern_cnt) = leak_vec(c_kernels);

    Box::into_raw(Box::new(PtxModuleResult {
        ok: if c.ok { 1 } else { 0 },
        msl_source: msl_ptr,
        msl_source_len: msl_len,
        error_message: opt_to_c_str(&c.error_message),
        ptx_version_major: c.ptx_version_major,
        ptx_version_minor: c.ptx_version_minor,
        sm_arch: c.sm_arch,
        reserved: 0,
        module_data_bytes: data_len,
        module_data_init: data_ptr,
        symbol_count: sym_cnt,
        symbols: syms_ptr,
        kernel_count: kern_cnt,
        kernels: kern_ptr,
    }))
}

#[no_mangle]
pub unsafe extern "C" fn ptx2msl_compile_module(ptx_source: *const c_char) -> *mut PtxModuleResult {
    ptx2msl_compile_module_cached(ptx_source, ptr::null())
}

#[no_mangle]
pub unsafe extern "C" fn ptx2msl_compile_module_cached(
    ptx_source: *const c_char,
    msl_path: *const c_char,
) -> *mut PtxModuleResult {
    if ptx_source.is_null() {
        return make_error_result("null ptx_source pointer".to_string());
    }
    let cstr = CStr::from_ptr(ptx_source);
    let src = match cstr.to_str() {
        Ok(s) => s,
        Err(e) => return make_error_result(format!("invalid UTF-8 PTX input: {e}")),
    };
    let cache_path = (!msl_path.is_null())
        .then(|| CStr::from_ptr(msl_path).to_str().ok())
        .flatten()
        .map(std::path::Path::new);
    if let Some(module) = cache_path.and_then(crate::translation_cache::load) {
        return compiled_to_c(module);
    }
    match parse_ptx(src) {
        Ok(module) => {
            let compiled = compile_module(&module);
            if let Some(path) = cache_path.filter(|_| compiled.ok) {
                let _ = crate::translation_cache::store(path, &compiled);
            }
            compiled_to_c(compiled)
        }
        Err(e) => make_error_result(e),
    }
}

unsafe fn free_c_str(p: *mut c_char) {
    if !p.is_null() {
        drop(CString::from_raw(p));
    }
}

#[no_mangle]
pub unsafe extern "C" fn ptx2msl_free_result(result: *mut PtxModuleResult) {
    if result.is_null() {
        return;
    }
    let res = Box::from_raw(result);
    free_c_str(res.msl_source);
    free_c_str(res.error_message);
    if !res.module_data_init.is_null() && res.module_data_bytes > 0 {
        drop(Vec::from_raw_parts(
            res.module_data_init,
            res.module_data_bytes as usize,
            res.module_data_bytes as usize,
        ));
    }
    if !res.symbols.is_null() && res.symbol_count > 0 {
        let syms = Vec::from_raw_parts(res.symbols, res.symbol_count as usize, res.symbol_count as usize);
        for s in syms {
            free_c_str(s.name);
        }
    }
    if !res.kernels.is_null() && res.kernel_count > 0 {
        let kerns = Vec::from_raw_parts(res.kernels, res.kernel_count as usize, res.kernel_count as usize);
        for k in kerns {
            free_c_str(k.name);
            free_c_str(k.msl_name);
            free_c_str(k.error_message);
            if !k.params.is_null() && k.param_count > 0 {
                drop(Vec::from_raw_parts(k.params, k.param_count as usize, k.param_count as usize));
            }
        }
    }
}
