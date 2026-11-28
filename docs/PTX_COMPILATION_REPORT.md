# BambuScan PTX -> MSL -> Metal Compilation Report

- **GPU Device**: `Apple M5 Max` (`maxThreadgroupMemoryLength = 32768` B)
- **Canonical PTX Modules**: 46 (`46` passed)
- **Entry Kernels**: 411 / 411 compiled to live `MTLComputePipelineState`
- **Spilled Static `.shared` (`> 32,768` B -> Unified Memory `[[buffer(4)]]`)**: 5 kernels
- **Total `ptx2msl` Translation Time**: 3661.83 ms
- **Total Cold Metal Compile Time**: 430032.61 ms
- **Total Warm `MTLBinaryArchive` Reload Time**: 263.36 ms

| DLL | Module | PTX Size | Kernels | Spilled (>32KB) | `ptx2msl` (ms) | Cold Metal (ms) | Warm Cache (ms) | Cache Hit | Status |
|---|---|---:|---:|---:|---:|---:|---:|:---:|:---:|
| `DeepFusion` | `mod_0000_sm89.ptx` | 7791014 B | 35/35 | 0 | 168.57 | 116.82 | 7.74 | YES | PASS |
| `DeepFusion` | `mod_0001_sm89.ptx` | 6158935 B | 12/12 | 0 | 39.53 | 20.64 | 0.75 | YES | PASS |
| `DeepFusion` | `mod_0002_sm89.ptx` | 10214 B | 4/4 | 0 | 0.27 | 7.60 | 0.23 | YES | PASS |
| `DeepFusion` | `mod_0003_sm89.ptx` | 8717848 B | 9/9 | 0 | 452.18 | 138.88 | 86.20 | YES | PASS |
| `DeepFusion` | `mod_0004_sm89.ptx` | 14742228 B | 6/6 | 0 | 1405.70 | 362500.03 | 61.03 | YES | PASS |
| `DeepFusion` | `mod_0005_sm89.ptx` | 7554885 B | 3/3 | 0 | 241.51 | 55845.79 | 34.94 | YES | PASS |
| `DeepFusion` | `mod_0006_sm89.ptx` | 2016478 B | 29/29 | 0 | 182.91 | 99.11 | 12.75 | YES | PASS |
| `DeepFusion` | `mod_0007_sm89.ptx` | 4663346 B | 21/21 | 0 | 691.02 | 161.53 | 26.73 | YES | PASS |
| `DeepFusion` | `mod_0008_sm89.ptx` | 8354 B | 4/4 | 0 | 0.19 | 8.32 | 0.25 | YES | PASS |
| `Mesh` | `mod_0000_sm89.ptx` | 114564 B | 2/2 | 0 | 6.89 | 6.75 | 0.51 | YES | PASS |
| `caitlyn` | `mod_0000_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `core_grail` | `mod_0000_sm89.ptx` | 101340 B | 15/15 | 0 | 5.18 | 22.20 | 0.55 | YES | PASS |
| `dragon` | `mod_0000_sm89.ptx` | 443036 B | 21/21 | 4 | 21.83 | 33.90 | 1.52 | YES | PASS |
| `dragon` | `mod_0001_sm89.ptx` | 4604 B | 1/1 | 0 | 0.40 | 3.72 | 0.10 | YES | PASS |
| `dragon` | `mod_0002_sm89.ptx` | 216400 B | 3/3 | 0 | 14.89 | 9.07 | 1.23 | YES | PASS |
| `dragon` | `mod_0003_sm89.ptx` | 66215 B | 1/1 | 0 | 4.55 | 4.26 | 0.29 | YES | PASS |
| `embroidery` | `mod_0000_sm89.ptx` | 140998 B | 5/5 | 0 | 8.29 | 10.01 | 0.93 | YES | PASS |
| `gemini` | `mod_0000_sm89.ptx` | 279087 B | 10/10 | 0 | 12.95 | 19.60 | 0.80 | YES | PASS |
| `multiresreconstruction` | `mod_0000_sm89.ptx` | 50446 B | 1/1 | 0 | 2.75 | 4.28 | 0.23 | YES | PASS |
| `multiresreconstruction` | `mod_0001_sm89.ptx` | 853317 B | 27/27 | 0 | 51.47 | 43.97 | 2.10 | YES | PASS |
| `multiresreconstruction` | `mod_0002_sm89.ptx` | 253073 B | 15/15 | 0 | 13.59 | 26.30 | 0.89 | YES | PASS |
| `multiresreconstruction` | `mod_0003_sm89.ptx` | 1314046 B | 3/3 | 0 | 98.00 | 10311.63 | 5.27 | YES | PASS |
| `recon_forte` | `mod_0000_sm89.ptx` | 325264 B | 18/18 | 0 | 15.12 | 353.74 | 1.22 | YES | PASS |
| `recon_forte` | `mod_0001_sm89.ptx` | 81 B | 0/0 | 0 | 0.06 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0002_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0003_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0004_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0005_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0006_sm89.ptx` | 9698 B | 4/4 | 0 | 0.62 | 7.68 | 0.30 | YES | PASS |
| `recon_forte` | `mod_0007_sm89.ptx` | 63978 B | 9/9 | 0 | 3.28 | 15.70 | 1.05 | YES | PASS |
| `recon_forte` | `mod_0008_sm89.ptx` | 11492 B | 3/3 | 0 | 0.52 | 6.25 | 0.21 | YES | PASS |
| `recon_forte` | `mod_0009_sm89.ptx` | 9732 B | 4/4 | 0 | 0.57 | 8.18 | 0.25 | YES | PASS |
| `recon_forte` | `mod_0010_sm89.ptx` | 289242 B | 14/14 | 0 | 20.96 | 21.91 | 0.96 | YES | PASS |
| `recon_forte` | `mod_0011_sm89.ptx` | 550387 B | 9/9 | 0 | 28.95 | 21.48 | 5.73 | YES | PASS |
| `recon_forte` | `mod_0012_sm89.ptx` | 26360 B | 6/6 | 0 | 0.82 | 11.08 | 0.45 | YES | PASS |
| `recon_forte` | `mod_0013_sm89.ptx` | 2519 B | 1/1 | 0 | 0.12 | 3.55 | 0.11 | YES | PASS |
| `recon_forte` | `mod_0014_sm89.ptx` | 568437 B | 48/48 | 0 | 27.38 | 69.27 | 2.56 | YES | PASS |
| `recon_forte` | `mod_0015_sm89.ptx` | 2663 B | 2/2 | 0 | 0.16 | 5.34 | 0.14 | YES | PASS |
| `recon_forte` | `mod_0016_sm89.ptx` | 37610 B | 4/4 | 0 | 2.24 | 8.12 | 0.41 | YES | PASS |
| `recon_forte` | `mod_0017_sm89.ptx` | 762383 B | 24/24 | 0 | 41.72 | 37.27 | 1.56 | YES | PASS |
| `recon_forte` | `mod_0018_sm89.ptx` | 81 B | 0/0 | 0 | 0.06 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0019_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0020_sm89.ptx` | 81 B | 0/0 | 0 | 0.05 | 0.00 | 0.00 | N/A | PASS |
| `recon_forte` | `mod_0021_sm89.ptx` | 1282869 B | 22/22 | 1 | 71.98 | 38.49 | 2.03 | YES | PASS |
| `stitch_glide` | `mod_0000_sm89.ptx` | 30641 B | 6/6 | 0 | 1.60 | 11.55 | 0.59 | YES | PASS |
| `stitch_glide` | `mod_0001_sm89.ptx` | 341532 B | 10/10 | 0 | 22.67 | 18.58 | 0.76 | YES | PASS |


## Apple Silicon Cliff & Optimization Summary

Compiling all `46` canonical `sm_89` PTX modules (`411` `.entry` kernels, `16` `.func` device helpers, `869,044` instructions) to Apple Metal (`Apple M5 Max`, macOS) required resolving seven Apple Silicon GPU and AGX LLVM compiler cliffs inside [emit.rs](file:///Users/ying/.t3/projects/bambus1-macport/crates/ptx2msl/src/emit.rs) and [bs_metal_runtime.mm](file:///Users/ying/.t3/projects/bambus1-macport/native/metal-runtime/bs_metal_runtime.mm):

1. **Software IEEE-754 `.f64` Emulation (`5,300` ops across `53` `.entry` kernels and `7` `.func` helpers in `7` DLLs)**: Apple Silicon Metal GPUs lack hardware FP64 ALU instructions; `ptx2msl` emits software IEEE-754 `uint2`/`ulong` `df64` helpers (`add`, `sub`, `mul`, `fma`, `div`, `rcp`, `sqrt`, `cvt`, `setp`, comparisons), preserving `double*` ABI layouts such as `gemini.dll`.
2. **Threadgroup Memory `> 32,768` B (`maxThreadgroupMemoryLength`) Spill (`5` kernels)**: Five kernels exceed Apple Silicon's `32,768`-byte hardware threadgroup memory cap (`4` in `dragon.dll` `mod_0000_sm89.ptx` at `47,360` B, `47,120` B, `45,568` B, and `33,856` B, plus `RealColor::gpu_compute_curve` in `recon_forte.dll` `mod_0021_sm89.ptx` at `36,864` B). Those static `.shared` allocations automatically spill to per-threadgroup slices in Unified Memory (`[[buffer(4)]]`), while kernels up to `32,768` B (including `dragon.dll`'s `32,768` B upsweep kernel) stay in hardware threadgroup SRAM.
3. **Per-Thread Unified Memory Stack (`[[buffer(5)]]` `device uchar* _ptx_lmem_pool`)**: Eliminates large private `thread` stack byte arrays for `.local` frames, `.func` parameter buffers (`_fn_params_buf`), interval-reused call-site parameter buffers (`_cparams`), and `_cframe` storage, preventing catastrophic AGX register spilling on large shaders (`DeepFusion`).
4. **Separate-Binary Non-Inlined `.func` Linking & `thread _PtxCtx&` ABI (`16` helpers across `4` modules)**: Compiles `.func` helpers (`DeepFusion/mod_0004`: `5`, `DeepFusion/mod_0005`: `2`, `multiresreconstruction/mod_0003`: `8`, `recon_forte/mod_0000`: `1`) once as `[[visible]]` functions via `MTLFunctionOptionCompileToBinary`, stores them in `MTLBinaryArchive`, and links caller kernels via `visible_function_table<void(thread _PtxCtx&, device uchar*)>` (`[[buffer(6)]]`) and `MTLLinkedFunctions.binaryFunctions`. Passing `_PtxCtx` by `thread` reference (`thread _PtxCtx&`) and saving/restoring `lmem_base` across calls is critical on Apple Silicon: passing a large `~160` B struct by value across separate `MTLLibrary` `[[visible]]` boundaries triggers indirect stack passing in AGX and drops the embedded `visible_function_table` handle on nested calls.
5. **Branchless Unaligned Memory Access (`packed_uchar2` / `packed_uchar4`)**: Apple M-series GPUs silently mask scalar pointer addresses `(ulong)p & ~3`, corrupting unaligned reads/writes, while byte-by-byte branch loops injected `>15,000` CFG diamonds per kernel. Template specializations using `packed_uchar2`/`packed_uchar4` compile branchlessly while preserving exact unaligned byte semantics.
6. **Apple AGX LLVM Compiler Backend Workarounds (`Apple M5 Max`)**:
   - **Avoid `-Os` (`MTLLibraryOptimizationLevelSize`)**: Default optimization avoids an `EXC_BAD_ACCESS` crash in `llvm::RegScavenger::backward()` inside `AGCModule<DynamicLibraryKey>::compileLLVMObject` when compiling large binary `.func` helpers (`DeepFusion/mod_0004` `march_cube`).
   - **Lower 32-bit `atom.exch` (`case 9`) via CAS Loop**: Both `_ptx_atom32_dev` and `_ptx_atom32_tg` implement `atom.exch.b32` with a lock-free `atomic_compare_exchange_weak_explicit` loop rather than `atomic_exchange_explicit`, working around an `llvm::MCObjectStreamer::emitInstruction` fatal compiler error triggered on `DeepFusion` `HashPool` allocation kernels (`mod_0000`, `mod_0006`, `mod_0007`).
