pub mod ast;
pub mod cfg;
pub mod emit;
pub mod ffi;
pub mod parser;
pub mod soft_fp64;
mod translation_cache;

pub use emit::{compile_module, CompiledKernel, CompiledModule, CompiledParam, CompiledSymbol};
pub use parser::parse_ptx;

pub fn compile_ptx_to_msl(ptx_source: &str) -> Result<CompiledModule, String> {
    let module = parse_ptx(ptx_source)?;
    let compiled = compile_module(&module);
    if compiled.ok {
        Ok(compiled)
    } else {
        Err(compiled
            .error_message
            .clone()
            .unwrap_or_else(|| "ptx2msl compilation failed".to_string()))
    }
}
