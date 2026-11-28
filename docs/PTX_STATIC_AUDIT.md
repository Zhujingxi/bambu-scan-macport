# Track 1: Static PTX, Fatbin & GPU Runtime Binary Audit

This document records the complete static extraction and instruction/memory/API audit of all Windows binaries (`*.dll`, `*.exe`) in Bambu Scan (`ExtractedApp/`), along with Apple Silicon (`arm64` / Metal) compatibility cliff risks and implementation guidance for `ptx2msl` and the macOS CUDA/GPU shim layer.

All figures below were generated and verified directly by [ptx_audit.py](file:///Users/ying/.t3/projects/bambus1-macport/tools/ptx_audit.py) against:

- **Input Windows binaries**: `~/Library/Application Support/BambuScan/ExtractedApp` (`272` PE binaries)
- **Canonical extracted PTX**: `~/Library/Application Support/BambuScan/ExtractedPTX/<dll_stem>/mod_XXXX_sm89.ptx` (`46` modules)
- **Machine-readable inventory**: `~/Library/Application Support/BambuScan/Audit/ptx_inventory.json`

---

## 1. Executive Summary

1. **Zero proprietary binaries in Git**: All extracted PTX files (`46` modules across `10` DLL directories) and JSON inventory live outside the repository under `~/Library/Application Support/BambuScan/`.
2. **Fatbin & SM uniformity**: Bambu Scan ships **`46` fatbin containers** across **`10` PTX-bearing DLLs** (`184` raw PTX + `184` raw ELF/cubin entries across `sm_61`, `sm_75`, `sm_86`, `sm_89`). Every fatbin's `kind=1` PTX entries are **raw LZ4 blocks** (`flags=0x2041`), not LZ4 frames. All `46` canonical modules target **PTX `8.4` / `sm_89` / `64`-bit**, containing **`411` `.entry` kernels**, **`16` `.func` device helpers**, and **`869,044` total PTX instructions**. Lower SMs (`sm_61`, `sm_75`, `sm_86`) contain **`0` extra symbols** absent from `sm_89`.
3. **Explicit zero-fatbin & vendor isolation**:
   - `SceneRenderer.dll` (`4,628,000` B) and `rc_super_resolution.dll` (`87,584` B) contain **`0` fatbins**.
   - `nvinfer_10.dll` (`208,655,400` B) is the third-party NVIDIA TensorRT 10 runtime (`394` fatbins: `896` cubin, `153` PTX across `sm_52`–`sm_90`); it is isolated under `vendor_third_party_fatbins` and excluded by default unless `--include-vendor` is passed.
   - `caitlyn.dll` (`135,200` B) contains `1` empty canonical PTX module (`82` B header only: `.version 8.4`, `.target sm_89`, `.address_size 64`, `0` `.entry`, `0` `.func`), acting as a CUDA/VRAM probe DLL.
4. **Apple Silicon cliff summary**:
   - **`.f64` double precision**: `5,300` instructions (`0.61%` of total) across `53` `.entry` kernels and `7` `.func` helpers in `7` DLLs — **no native `.f64` ALU in Apple Metal**, requiring `.f32` lowering or software `df64` emulation (with two `gemini.dll` kernels taking `double*` device buffers).
   - **Shared memory `>= 32,768` B (`maxThreadgroupMemoryLength`)**: `6` `.entry` kernels (`5` CUB `DeviceRadixSort` `Policy900` kernels in `dragon.dll` up to `47,360` B + `RealColor::gpu_compute_curve` in `recon_forte.dll` at `36,864` B) fail Metal's `32,768` B threadgroup limit unless replaced/retuned; `4` more kernels sit at `24,577–31,744` B (`gemini.dll` `cal_dataAi`/`cal_dataBi` drop below 16 KiB if `double` lowers to `float`), and `24` Thrust/CUB kernels use `extern .shared`.
   - **Textures / Surfaces**: `0` `tex.*`, `0` `tld4.*`, `0` `suld.*`, `0` `.texref`/`.surfref`. Exactly **`2` `sust.b.2d.b32.trap` instructions** exist, both in `embroidery.dll` (`_Z31UnpackRenderTargetSurfaceKernelPKyyyii`) using bindless `.u64` `cudaSurfaceObject_t` handles.
   - **Warp intrinsics**: `2,518` instructions (`shfl.sync.*`: `2,015`, `vote.*`: `296`, `bar.warp.sync`: `207`) across `92` kernels in `5` DLLs; zero `activemask`, `match.*`, or `redux.*`. Apple GPU `simdgroup` width is 32 threads, mapping cleanly to `shfl`/`vote`/`simdgroup_barrier`, subject to divergent-lane mask semantics.
   - **64-bit & float atomics**: `267` of `19,938` `atom`/`red` ops across `7` kernels in `4` DLLs (`red.add.f32`: `187`, `red.global.add.f32`: `71`, `atom.global.cas.b64`: `8`, `red.global.min.u64`: `1`). Metal supports `atomic_fetch_add_explicit(device atomic_float*)` natively (Metal 3+), while 64-bit CAS/min require Metal 3.1+ 64-bit atomics or CAS-loop lowering.
5. **`gpu_info.dll` & runtime probe trap**: `gpu_info.dll` probes GPUs via `vulkan-1.dll` (`VK_EXT_memory_budget`) and computes **Shared GPU Memory** exclusively from Vulkan heaps lacking `VK_MEMORY_HEAP_DEVICE_LOCAL_BIT` (`flags & 1 == 0`). On Apple Silicon unified memory, stock MoltenVK exposes `0` non-device-local heaps, causing `gpu_info.dll` to return `0.0` MiB and causing both `SceneRenderer.dll` and `DeepFusion.dll` (`0.1f`, `1.0f`, `1160.0f`, `1224.0f` MiB checks) to fail.

---

## 2. Fatbin Container Format & Per-DLL Inventory

### 2.1 Fatbin Binary Format Observed

Every PTX-bearing Bambu Scan DLL embeds standard NVIDIA fatbin headers (`magic = 0xba55ed50`, `version = 0x0001`, `header_size = 16`, 64-bit `fat_size`), followed by concatenated fatbin entry records:

- **`kind = 1` (PTX)**: `flags = 0x2041` (`bit 13` = `0x2000` LZ4 compressed, `64`-bit). Contrary to older tools expecting LZ4 frame magic (`0x184D2204`), NVCC 12 (`CUDA 12.x`) stores a **raw LZ4 block** of compressed length `entry_size` (offset `+0x10`) and uncompressed length `uncompressed_size` (offset `+0x38`). Decompression yields valid UTF-8 `.version 8.4` / `.target sm_XX` / `.address_size 64` PTX text (often trailing padded with NUL bytes stripped during canonical export).
- **`kind = 2` (ELF/cubin)**: `flags = 0x41` (uncompressed 64-bit `sm_61`, `sm_75`, `sm_86`, `sm_89` cubins).

Each fatbin contains **8 entries**: 1 cubin + 1 PTX for each of `sm_61`, `sm_75`, `sm_86`, `sm_89`.

### 2.2 Complete DLL Inventory (`ExtractedApp`)

| DLL | Tier | Size (B) | Fatbins | Raw PTX | Raw Cubin | Canonical PTX (`sm_89`) | `.entry` Kernels | `.func` Helpers | Total PTX Instrs | Extra Lower-SM Symbols |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `DeepFusion.dll` | Primary | 126,781,472 | 9 | 36 | 36 | 9 | 123 | 7 | 637,636 | 0 |
| `recon_forte.dll` | Primary | 14,372,896 | 22 | 88 | 88 | 22 | 168 | 1 | 109,775 | 0 |
| `multiresreconstruction.dll` | Primary | 9,059,872 | 4 | 16 | 16 | 4 | 46 | 8 | 72,592 | 0 |
| `dragon.dll` | Primary | 3,149,856 | 4 | 16 | 16 | 4 | 26 | 0 | 19,719 | 0 |
| `Mesh.dll` | Primary | 10,374,688 | 1 | 4 | 4 | 1 | 2 | 0 | 3,342 | 0 |
| `stitch_glide.dll` | Auxiliary | 2,551,328 | 2 | 8 | 8 | 2 | 16 | 0 | 11,666 | 0 |
| `gemini.dll` | Auxiliary | 1,123,872 | 1 | 4 | 4 | 1 | 10 | 0 | 7,454 | 0 |
| `embroidery.dll` | Auxiliary | 555,040 | 1 | 4 | 4 | 1 | 5 | 0 | 4,051 | 0 |
| `core_grail.dll` | Auxiliary | 1,211,424 | 1 | 4 | 4 | 1 | 15 | 0 | 2,809 | 0 |
| `caitlyn.dll` | Auxiliary | 135,200 | 1 | 4 | 4 | 1 | 0 | 0 | 0 | 0 |
| **Total (10 PTX DLLs)** | — | **169,315,584** | **46** | **184** | **184** | **46** | **411** | **16** | **869,044** | **0** |

**Explicit non-PTX / third-party binaries verified**:
- `SceneRenderer.dll` (`4,628,000` B): `0` fatbins (OpenGL rendering + NVML/CUDA/Vulkan memory/GL-interop consumer).
- `rc_super_resolution.dll` (`87,584` B): `0` fatbins (TensorRT inference host wrapper using `nvinfer_10.dll`).
- `nvinfer_10.dll` (`208,655,400` B): Third-party NVIDIA TensorRT 10 runtime with `394` fatbins (`896` cubins, `153` PTX across `sm_52`: `1`, `sm_75`: `261`, `sm_80`: `157`, `sm_86`: `288`, `sm_89`: `83`, `sm_90`: `259`).
- All remaining `259` PE binaries in `ExtractedApp`: `0` fatbins.

---

## 3. Global PTX Characteristics, Opcode Histogram & Special Registers

### 3.1 PTX Version, Target & Addressing

All `46` canonical PTX modules share identical header metadata:
- `.version 8.4` (`46 / 46`)
- `.target sm_89` (`46 / 46`)
- `.address_size 64` (`46 / 46`)

### 3.2 Complete Base Opcode Histogram (46 Opcodes, `869,044` Instructions)

| Rank | Base Opcode | Count | Share | Rank | Base Opcode | Count | Share |
|---:|---|---:|---:|---:|---|---:|---:|
| 1 | `ld` | 111,602 | 12.84% | 24 | `bfi` | 3,043 | 0.35% |
| 2 | `mov` | 93,229 | 10.73% | 25 | `neg` | 2,977 | 0.34% |
| 3 | `setp` | 90,548 | 10.42% | 26 | `cvta` | 2,524 | 0.29% |
| 4 | `bra` | 85,597 | 9.85% | 27 | `shfl` | 2,015 | 0.23% |
| 5 | `add` | 83,898 | 9.65% | 28 | `membar` | 2,008 | 0.23% |
| 6 | `mul` | 61,392 | 7.06% | 29 | `sqrt` | 1,212 | 0.14% |
| 7 | `and` | 47,399 | 5.45% | 30 | `rem` | 1,028 | 0.12% |
| 8 | `st` | 43,412 | 5.00% | 31 | `bar` | 928 | 0.11% |
| 9 | `cvt` | 43,302 | 4.98% | 32 | `popc` | 726 | 0.08% |
| 10 | `sub` | 27,562 | 3.17% | 33 | `not` | 711 | 0.08% |
| 11 | `shr` | 27,387 | 3.15% | 34 | `call` | 689 | 0.08% |
| 12 | `xor` | 21,300 | 2.45% | 35 | `max` | 446 | 0.05% |
| 13 | `selp` | 17,625 | 2.03% | 36 | `ret` | 427 | 0.05% |
| 14 | `atom` | 16,097 | 1.85% | 37 | `vote` | 296 | 0.03% |
| 15 | `fma` | 15,294 | 1.76% | 38 | `rcp` | 161 | 0.02% |
| 16 | `abs` | 10,953 | 1.26% | 39 | `rsqrt` | 74 | 0.01% |
| 17 | `mad` | 9,710 | 1.12% | 40 | `ex2` | 40 | <0.01% |
| 18 | `or` | 9,556 | 1.10% | 41 | `nanosleep` | 36 | <0.01% |
| 19 | `div` | 9,167 | 1.05% | 42 | `clz` | 34 | <0.01% |
| 20 | `shl` | 8,934 | 1.03% | 43 | `brev` | 24 | <0.01% |
| 21 | `prmt` | 6,801 | 0.78% | 44 | `lop3` | 11 | <0.01% |
| 22 | `min` | 5,025 | 0.58% | 45 | `sust` | 2 | <0.01% |
| 23 | `red` | 3,841 | 0.44% | 46 | `exit` | 1 | <0.01% |

Notably absent (all **`0`** occurrences): `tex`, `tld4`, `txq`, `suld`, `suq`, `dp4a`, `dp2a`, `wmma`, `mma`, `cp.async`, `ldmatrix`, `activemask`, `match`, `redux`, `elect`, `sin`, `cos`, `lg2`, `tanh`. (`427` `ret` instructions match `411` `.entry` + `16` `.func` functions.)

### 3.3 Key Opcode Family Splits (`384` Total Full Variants)

- **`ld` (`111,602`, `76` variants)**: `ld.u32` (`23,128`), `ld.global.u32` (`20,358`), `ld.volatile.u32` (`10,869`), `ld.global.u64` (`8,875`), `ld.local.f32` (`8,385`), `ld.global.u8` (`5,113`), `ld.local.u64` (`4,133`), `ld.shared.u32` (`3,566`), `ld.f32` (`3,423`), `ld.u64` (`3,185`), `ld.global.f32` (`2,192`), `ld.param.u64` (`2,070`), `ld.shared.u16` (`1,569`), `ld.shared.u8` (`1,517`), `ld.v4.u8` (`1,310`), `ld.param.u32` (`1,186`), `ld.local.u32` (`1,146`), `ld.u8` (`1,034`), plus `.nc`, `.v2`/`.v4`, `.relaxed.gpu.v2.u32` (`48`), `.volatile.shared.{u32,f64}`, and `.f64` variants (`385` loads).
- **`st` (`43,412`, `57` variants)**: `st.u32` (`6,051`), `st.param.b64` (`5,856`), `st.global.f32` (`5,186`), `st.local.u32` (`5,100`), `st.local.f32` (`3,683`), `st.global.u32` (`3,251`), `st.shared.u32` (`1,603`), `st.v4.u8` (`1,422`), `st.v2.u8` (`1,095`), `st.u8` (`1,057`), `st.v4.u32` (`984`), `st.v2.u32` (`835`), `st.param.b32` (`753`), `st.u16` (`624`), `st.global.u8` (`543`), plus `.relaxed.gpu.v2.u32` (`30`), `.volatile.shared.{u32,f64}`, and `.f64` variants (`262` stores). Note high generic-pointer usage (`ld.u32`/`ld.volatile.u32`/`st.u32`) in `DeepFusion.dll` pointer-chasing / hash-table kernels, requiring `cvta.to.*` / generic address space tracking or Metal pointer-space inference in `ptx2msl`.
- **`cvt` (`43,302`, `33` variants)**: `cvt.u32.u16` (`10,243`), `cvt.s64.s32` (`8,941`), `cvt.u64.u32` (`8,059`), `cvt.u32.u64` (`3,679`), `cvt.rn.f32.u16` (`3,356`), `cvt.rzi.s32.f32` (`1,932`), `cvt.u16.u32` (`1,490`), `cvt.rn.f32.s32` (`1,467`), `cvt.f64.f32` (`807`), `cvt.rn.f32.f64` (`688`), `cvt.rn.f16.f32` (`252`), `cvt.f32.f16` (`15`), plus integer narrowing/widening and rounding modes (`.rn`/`.rz`/`.rm`/`.rp` + `.sat`).
- **`atom` (`16,097`, `13` variants)**: `atom.max.s32` (`4,197`), `atom.exch.b32` (`3,790`), `atom.global.exch.b32` (`2,321`), `atom.cas.b32` (`1,736`), `atom.global.max.s32` (`1,521`), `atom.global.add.u32` (`958`), `atom.global.cas.b32` (`797`), `atom.add.u32` (`739`), `atom.max.u32` (`13`), `atom.shared.add.u32` (`11`), **`atom.global.cas.b64` (`8`)**, `atom.global.min.u32` (`4`), `atom.global.max.u32` (`2`).
- **`red` (`3,841`, `10` variants)**: `red.global.add.u32` (`2,607`), `red.add.u32` (`865`), **`red.add.f32` (`187`)**, **`red.global.add.f32` (`71`)**, `red.shared.add.u32` (`66`), `red.global.or.b32` (`17`), `red.global.max.s32` (`14`), `red.global.min.s32` (`12`), `red.global.min.u32` (`1`), **`red.global.min.u64` (`1`)**.
- **`shfl` (`2,015`, `4` variants)**: `shfl.sync.bfly.b32` (`1,216`), `shfl.sync.idx.b32` (`400`), `shfl.sync.up.b32` (`222`), `shfl.sync.down.b32` (`177`).
- **`vote` (`296`, `4` variants)**: `vote.ballot.sync.b32` (`234`), `vote.sync.ballot.b32` (`26`), `vote.sync.any.pred` (`24`), `vote.sync.all.pred` (`12`).
- **`bar` (`928`, `4` variants)**: `bar.sync` (`718`), `bar.warp.sync` (`207`), `bar.red.and.pred` (`2`), `bar.red.or.pred` (`1`).
- **`tex` (`0`) / `tld4` (`0`) / `suld` (`0`) / `sust` (`2`)**: `sust.b.2d.b32.trap` (`2` in `embroidery.dll`).
- **`lop3` (`11`) / `dp4a` (`0`) / `prmt` (`6,801`)**: `lop3.b32` (`11` in `recon_forte/mod_0016_sm89.ptx` `median_kernel_3x3_8u_v4`), `prmt.b32` (`6,801`, predominantly `DeepFusion.dll` / `dragon.dll` / `recon_forte.dll` byte unpacking & permutation).
- **`bra` (`85,597`, `2` variants) & `call` (`689`, `1` variant)**: `bra` (`69,277`), `bra.uni` (`16,320`), `call.uni` (`689` across `DeepFusion.dll`, `multiresreconstruction.dll`, `recon_forte.dll`).
- **`membar` (`2,008`, `2` variants), `nanosleep` (`36`), `exit` (`1`)**: `membar.gl` (`1,970` across `41` functions: `DeepFusion.dll` `1,965`, `gemini.dll` `2`, `stitch_glide.dll` `2`, `recon_forte.dll` `1`), `membar.cta` (`38`), `nanosleep.u32` (`36` across `6` `thrust::unique` decoupled-lookback kernels in `DeepFusion.dll` and `multiresreconstruction.dll`), `exit` (`1` in `dragon.dll` CUB `DeviceRadixSortOnesweepKernel`).

### 3.4 Special Registers Referenced

| Special Register | Reads | Notes |
|---|---:|---|
| `%tid.x` | 560 | `thread_position_in_threadgroup.x` |
| `%ctaid.x` | 412 | `threadgroup_position_in_grid.x` |
| `%ntid.x` | 295 | `threads_per_threadgroup.x` |
| `%laneid` | 129 | `thread_index_in_simdgroup` (`0..31` on Apple GPU) |
| `%tid.y` | 122 | `thread_position_in_threadgroup.y` |
| `%ctaid.y` | 121 | `threadgroup_position_in_grid.y` |
| `%ntid.y` | 117 | `threads_per_threadgroup.y` |
| `%nctaid.x` | 38 | `threadgroups_per_grid.x` |
| `%lanemask_ge` | 12 | `uint32_t(-1) << laneid` |
| `%lanemask_le` | 10 | `(laneid == 31) ? 0xFFFFFFFFu : ((1u << (laneid + 1)) - 1u)` |
| `%tid.z` | 7 | `thread_position_in_threadgroup.z` |
| `%lanemask_lt` | 2 | `(1u << laneid) - 1u` |
| `%ntid.z` | 1 | `threads_per_threadgroup.z` |

Zero references to `%warpid`, `%nwarpid`, `%smid`, `%clock`, `%clock64`, or `%globaltimer`.

---

## 4. Memory Space Breakdown (`.shared`, `.local`, `.const`, `.global`)

| DLL | Static `.shared` `.entry` Count | `extern .shared` `.entry` Count | `.local` `.entry` Count / Bytes | `.local` All Fns (incl. `.func`) | `.const` Decls | `.global` Decls / Bytes |
|---|---:|---:|---:|---:|---:|---:|
| `DeepFusion.dll` | 4 | 15 | 20 / 14,360 B | 27 / 27,952 B | 0 | 254 / 7,358,503 B |
| `recon_forte.dll` | 59 | 0 | 14 / 2,348 B | 14 / 2,348 B | 0 | 6 / 65 B |
| `multiresreconstruction.dll` | 7 | 7 | 9 / 15,760 B | 10 / 15,920 B | 0 | 80 / 17,189 B |
| `dragon.dll` | 9 | 0 | 6 / 5,872 B | 6 / 5,872 B | 0 | 20 / 66 B |
| `Mesh.dll` | 0 | 0 | 2 / 21,696 B | 2 / 21,696 B | 0 | 1 / 24 B |
| `gemini.dll` | 2 | 2 | 1 / 288 B | 1 / 288 B | 0 | 24 / 27 B |
| `stitch_glide.dll` | 2 | 0 | 4 / 388 B | 4 / 388 B | 0 | 1 / 24 B |
| `embroidery.dll` | 0 | 0 | 0 / 0 B | 0 / 0 B | 0 | 0 / 0 B |
| `core_grail.dll` | 0 | 0 | 0 / 0 B | 0 / 0 B | 0 | 0 / 0 B |
| `caitlyn.dll` | 0 | 0 | 0 / 0 B | 0 / 0 B | 0 | 0 / 0 B |
| **Total** | **83** | **24** | **56 / 60,712 B** | **64 / 74,464 B** | **0** | **386 / 7,375,898 B** |

*(Note: In [ptx_inventory.json](file:///Users/ying/Library/Application%20Support/BambuScan/Audit/ptx_inventory.json), `global_mem_decls_count = 400` counts all `400` module-scope memory declarations across canonical modules: `386` `.global` declarations totaling `7,375,898` B plus `14` `.extern .shared` `shmem[]` module declarations.)*

Key observations for `ptx2msl` / Metal runtime:
- **`.local` (`56` kernels / `8` `.func`, `74,464` B max total static stack)**: Largest static `.local` frames are `Mesh.dll` `filterKernel` and `multifilterKernel` (`10,848` B each), `multiresreconstruction.dll` `leafInitNormalKernel` (`7,136` B) & `leafStartEndN_Kernel` (`6,992` B), `DeepFusion.dll` `computeMeshSingleRGBKernel` (`4,272` B) & `computeMeshSingleKernel` (`4,248` B), `point_fusion::computeRayCastingKernel` (`3,088` B), and `dragon.dll` `filterCudaKDKernel` (`2,160` B). Because Metal `thread` address space spills large private arrays to device memory anyway (and huge register pressure causes shader compile slowdowns), `ptx2msl` must map `.local` arrays `<= ~256` B to `thread` arrays and spill large `.local` allocations (`10,848` B) or `DeepFusion` helper `.local` frames (`march_cube` `3,712` B) into per-thread scratch device buffers or thread-local `thread uint8_t local_mem[N]` only after verifying Apple Metal compiler stack limits!
- **`.const` = `0`**: No PTX `.const` banks exist; lookup tables live in **initialized `.global` arrays**:
  - `DeepFusion.dll`: `5` voxel/marching-cubes modules (`mod_0000`, `mod_0001`, `mod_0003`, `mod_0004`, `mod_0005`) each embed identical initialized lookup tables: `cube_pix` (`1,442,528` B each), `trans_table` (`12,288` B each), `march_table` (`10,240` B each), `reflect_get` (`6,128` B each).
  - `multiresreconstruction.dll`: `table` (`10,240` B in `mod_0003`), `SUB_SCALE_TABLE` (`6,144` B in `mod_0001`), `nei_table` (`336` B in `mod_0001`).
  - `recon_forte.dll` (`mod_0021`): `4` writable `8`-byte `.u64` device pointer symbols (`_ZN9RealColor22speckle0_ImageAvg0_ptrE`, `...Avg1_ptrE`, `...Image0_ptrE`, `...Image1_ptrE`) populated from host via `__cudaRegisterVar` + `cudaMemcpyToSymbol`!
  - `gemini.dll` (`mod_0000`): mutable `.global .u32 done_block_count` (`4` B) used for inter-block reduction completion tracking (`cal_dataAi` / `cal_dataBi`).
  - Runtime implication: `ptx2msl` and the runtime must support **initialized constant/device buffers bound to modules** plus **`__cudaRegisterVar` + `cudaMemcpyToSymbol` relocation** for mutable `.global` variables (like `speckle0_Image*_ptr` in `recon_forte.dll` and `done_block_count` zero-init in `gemini.dll`).

---

## 5. Explicit Apple Silicon Cliff Risks & Mitigations

### Risk 1: `.f64` Double Precision (`5,300` Instructions)

Apple Silicon GPUs (`M1`–`M5`) have **no hardware FP64 ALU** in Metal Shading Language (`double` is a compile-time error in Metal). Across Bambu Scan, **`5,300` `.f64` instructions** (`43` distinct `.f64` opcodes) appear across **`7` DLLs**, **`53` `.entry` kernels** (transitively), and **`7` `.func` helpers**:

- **Instruction category breakdown**:
  - Conversions / moves / selects (`2,259`): `cvt.f64.f32` (`807`), `mov.f64` (`581`), `cvt.rn.f32.f64` (`688`), `cvt.rn.f64.s64` (`58`), `cvt.rn.f64.s32` (`55`), `selp.f64` (`47`), `cvt.rzi.s32.f64` (`16`), `cvt.rzi.f64.f64` (`3`), `cvt.rn.f64.s16` (`3`), `cvt.rn.f64.u16` (`1`)
  - Arithmetic / math (`2,217`): `mul.f64` (`805`), `abs.f64` (`484`), `add.f64` (`480`), `fma.rn.f64` (`184`), `sub.f64` (`110`), `div.rn.f64` (`93`), `sqrt.rn.f64` (`25`), `rcp.rn.f64` (`12`), `neg.f64` (`11`), `add.rn.f64` (`5`), `mul.rn.f64` (`4`), `max.f64` (`2`), `min.f64` (`1`), `rcp.approx.ftz.f64` (`1`)
  - Loads / stores (`623`): `ld.shared.f64` (`156`), `st.shared.f64` (`104`), `ld.global.f64` (`99`), `ld.volatile.shared.f64` (`78`), `st.local.f64` (`75`), `st.global.f64` (`53`), `st.volatile.shared.f64` (`26`), `ld.local.f64` (`24`), `ld.param.f64` (`4`), `st.param.f64` (`4`)
  - Comparisons (`201`): `setp.{ge,lt,leu,gt,le,gtu,ltu,eq,geu}.f64` (`73+27+21+20+19+17+13+7+4 = 201`)

- **Affected DLLs, helpers & root causes**:

| DLL | Kernels | Helpers | Direct / Transitive `.f64` Ops | Primary Usage Pattern |
|---|---:|---:|---:|---|
| `DeepFusion.dll` | 11 | 6 | 1,706 / 2,942 | `march_cube`/`updatePoint_lock` (`fabs((double)x)` / voxel scale), `findVoxelWork`/`Sub`, `point_fusion::computeFieldDataKernel` (`679`) |
| `gemini.dll` | 5 | 0 | 1,409 / 1,409 | **True `double*` (`Pd`) & `Eigen::Matrix<double,4,4>`**: `cal_dataAi` (`687`), `cal_dataBi` (`589`), `transformPointkernel` (`66`), `get_valid_data` (`61`), `all_search` (`6`) |
| `recon_forte.dll` | 19 | 1 | 479 / 603 | **`__internal_accurate_pow`** (`124` in `mod_0000`) called by `multi_laser_plane_check_mode5_cuda` (`129` direct -> `253` trans), plus accidental float->double literals (`74` each in `fix_disparity_cuda`, `step0`, `step1`) |
| `multiresreconstruction.dll` | 6 | 0 | 224 / 224 | `leafMergedFieldKernel` (`90`), `leafInitNormalKernel_id` (`48`), `leafInitNormalKernel` (`32`), `leafFineNormalKernel` (`32`), `computeAutoMultiRes_v4` (`12`), `leafFineFiledDatalKernel` (`10`) |
| `stitch_glide.dll` | 6 | 0 | 135 / 135 | `GPU_COMPUTE_DESC` (`105`), `cal_best_match` (`19`), `bf_match_gpu` (`3`), `GPU_OAST_*` (`8` combined) |
| `dragon.dll` | 4 | 0 | 119 / 119 | `deleteOutliersKDKernel` (`65`), `filterCudaKDKernel` (`26`), `do_knn` (`20`), `do_rsi` (`8`) |
| `Mesh.dll` | 2 | 0 | 36 / 36 | `filterKernel` (`18`), `multifilterKernel` (`18`) |

**Recommendation for `ptx2msl`**:
1. **Default path — software `df64` (double-float pair) for ABI-visible `.f64` pointers (`gemini.dll`), optional fast `.f32` promotion bypass elsewhere**: Notice **`gemini.dll`** (`cal_dataAi`, `cal_dataBi`, `get_valid_data`, `transformPointkernel`) reads/writes IEEE-754 64-bit `double` values in host-allocated `double*` (`Pd`) buffers (`ld.global.f64` = `99`, `st.global.f64` = `53`, `ld.param.f64` = `4`, `st.param.f64` = `4`). You **cannot** blindly change `double*` memory loads/stores to 32-bit `float*` without corrupting ABI layouts unless you decode/encode IEEE-754 `uint64_t` bit patterns! Providing an inline IEEE-754 `uint2`/`ulong` <-> `df64` (Dekker/Knuth double-float, ~53 bits mantissa vs 53 bits in IEEE FP64) helper in MSL handles `double*` ABI + `cal_dataAi`/`cal_dataBi` accumulators + `Eigen::Matrix4d` without corrupting ICP convergence or host expectations.
2. For internal `cvt.f64.f32` -> `mul/abs` -> `cvt.rn.f32.f64` idioms (nearly all of `DeepFusion.dll`, `recon_forte.dll` `__internal_accurate_pow`, `Mesh.dll`, `dragon.dll`, `stitch_glide.dll`, `multiresreconstruction.dll`), peephole lowering to `.f32` (or `df64` fallback if `--strict-f64`) eliminates `~95%` of runtime cost and avoids compiler bloat.

---

### Risk 2: Shared Memory `>= 32,768` B (`maxThreadgroupMemoryLength`) & `extern .shared`

On Apple Silicon (`M1`–`M5 Max`), `MTLDevice.maxThreadgroupMemoryLength` is strictly **`32,768` bytes**. Across Bambu Scan, **`83` `.entry` kernels** allocate static `.shared` memory (`1`–`47,360` B), and **`24` `.entry` kernels** use `extern .shared` (total `107` kernels; `328` `.entry` kernels have `0` static shared memory).

**Distribution of static `.shared` across `411` `.entry` kernels**: `0` B (`328`), `1–1,024` B (`16`), `1,025–8,191` B (`43`), `8,192–16,383` B (`13`), `16,384–32,767` B (`5`), `== 32,768` B (`1`), `> 32,768` B (`5`).

#### Kernels At or Over `32,768` B (`6` Kernels — Will Fail Metal Pipeline Creation As-Is)

| DLL | Module | Kernel | Static `.shared` (B) | Hints | Source / Notes |
|---|---|---|---:|---|---|
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortDownsweepKernel<Policy900, true, false, uint64_t, NullType, uint32_t>` | **47,360** | `.maxntid 256,1,1` | CUB 2.3 `Policy900` (`sm_90` radix policy!) |
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::RadixSortScanBinsKernel<Policy900, uint32_t>` | **47,120** | `.maxntid 512,1,1`, `.minnctapersm 1` | CUB 2.3 `Policy900` |
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortDownsweepKernel<Policy900, false, false, uint64_t, NullType, uint32_t>` | **45,568** | `.maxntid 512,1,1` | CUB 2.3 `Policy900` |
| `recon_forte.dll` | `mod_0021_sm89.ptx` | `RealColor::gpu_compute_curve(Point3dDeviceHost*, int, int, int, int)` | **36,864** | None | Two arrays: `window[27648]` + `windowUSE[9216]` |
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortSingleTileKernel<Policy900, false, uint64_t, ...>` | **33,856** | `.maxntid 256,1,1`, `.minnctapersm 1` | CUB 2.3 `Policy900` |
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortUpsweepKernel<Policy900, false, false, ...>` | **32,768** | `.maxntid 256,1,1` | Exact 32 KiB boundary (leaves `0` headroom) |

#### Near-Limit Static `.shared` (`16,384–32,767` B)

| DLL | Module | Kernel | Static `.shared` (B) | Hints | Notes |
|---|---|---|---:|---|---|
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortOnesweepKernel<Policy900, ...>` | **31,744** | `.maxntid 384,1,1` | Just under 32 KiB; **uses `exit`** |
| `gemini.dll` | `mod_0000_sm89.ptx` | `cal_dataAi(int, double*, ...)` | **28,673** | None | `SHB0..SHB6` (`7 x 4096` B `double`!) + `1` B `is_last_block` |
| `recon_forte.dll` | `mod_0021_sm89.ptx` | `RealColor::smooth_disp_nodelete_sgm_r_(...)` | **25,600** | None | `window_xyz[19200]` + `windowUSE[6400]` |
| `gemini.dll` | `mod_0000_sm89.ptx` | `cal_dataBi(int, double*, ...)` | **24,577** | None | `SHB0..SHB5` (`6 x 4096` B `double`!) + `1` B `is_last_block` |
| `dragon.dll` | `mod_0000_sm89.ptx` | `cub::DeviceRadixSortUpsweepKernel<Policy900, true, false, ...>` | **16,384** | `.maxntid 256,1,1` | CUB `Policy900` |

*(Plus `13` kernels at `8,192` B: `1` `DeviceRadixSortHistogramKernel` in `dragon.dll` + `12` `sgm::winner_takes_all_kernel` variants in `recon_forte/mod_0017_sm89.ptx`.)*

#### `extern .shared` Dynamic Threadgroup Memory (`24` `.entry` Kernels)

- `DeepFusion.dll`: `15` kernels across `mod_0000`, `mod_0001`, `mod_0003`, `mod_0006`, `mod_0007`:
  - `5x` `thrust::cuda_cub::core::_kernel_agent<UniqueAgent<...>>` (`.maxntid 64,1,1`, symbol `thrust::...::core::shmem`)
  - `5x` `cub::DeviceMergeSortBlockSortKernel<...Policy600...>` (`.maxntid 256,1,1`, symbol `cub::...::shmem`)
  - `5x` `cub::DeviceMergeSortMergeKernel<...Policy600...>` (`.maxntid 256,1,1`, symbol `cub::...::shmem`)
- `multiresreconstruction.dll`: `7` kernels across `mod_0001` (`2x` `DeviceMergeSort{BlockSort,Merge}Kernel`) and `mod_0002` (`1x` `UniqueAgent` `.maxntid 64,1,1` + `4x` `DeviceMergeSort{BlockSort,Merge}Kernel` `.maxntid 256,1,1`).
- `gemini.dll`: `2` kernels in `mod_0000` (`DeviceMergeSortBlockSortKernel` & `DeviceMergeSortMergeKernel` sorting `float`, `.maxntid 256,1,1`).

**Recommendation for `ptx2msl` & runtime**:
1. **`dragon.dll` `cub::DeviceRadixSort*` (`5` >=32 KiB + `1` 31.7 KiB)**: Rather than hacking `Policy900` PTX shared-memory layouts (which hardcode `Policy900` block/tile constants), **intercept the `dragon.dll` sort kernels or `cudaLaunchKernel` targets** by kernel name and dispatch an equivalent native Metal radix sort (`uint64_t` keys, `uint32_t` values) within the `32,768` B budget — OR spill `temp_storage` above 32 KiB to a per-threadgroup slice of a scratch `MTLBuffer` (slower, but purely automatic inside `ptx2msl`!). Note `Policy900` was compiled unconditionally even into `sm_89` PTX because CUB selects Hopper/Ada policies via template dispatch!
2. **`recon_forte.dll` `RealColor::gpu_compute_curve` (`36,864` B)**: `ptx2msl` can implement automatic **threadgroup-to-device spill** for `.shared` allocations > `32,768` B (`device uint8_t* tg_spill_base + threadgroup_id * 36864` using an extra hidden buffer slot, with `threadgroup_barrier(mem_flags::mem_device)` replacing `bar.sync`). Since `threadgroup` spill preserves exact PTX semantics with zero manual kernel rewrites, that single fallback handles `gpu_compute_curve` (and any oversized `extern .shared` `sharedMemBytes` launch!) out of the box.
3. **`extern .shared`**: Lower to a Metal `threadgroup uint8_t*` passed via `encoder.setThreadgroupMemoryLength(max(16, sharedMemBytes), index: 0)` at `cudaLaunchKernel` time (with automatic fallback to a device spill buffer if `sharedMemBytes > 32768`).
4. **Hints `.maxntid` / `.minnctapersm`**: Map `.maxntid x,y,z` to Metal `[[max_total_threads_per_threadgroup(x*y*z)]]` (and validate launch `blockDim` against it).

---

### Risk 3: Texture & Surface Instructions (`2` `sust` Ops)

- `tex.*`: **`0`** | `tld4.*`: **`0`** | `suld.*`: **`0`** | `.texref` / `.surfref`: **`0`**
- `sust.*`: **`2`** occurrences of `sust.b.2d.b32.trap [%rd2, {%r14, %r2}], {%r13};` and `sust.b.2d.b32.trap [%rd3, {%r14, %r2}], {%r12};` in **`embroidery.dll`** (`mod_0000_sm89.ptx`, kernel `_Z31UnpackRenderTargetSurfaceKernelPKyyyii`).
- Notice PTX passes **bindless `u64` `cudaSurfaceObject_t` handles** (`%rd2`, `%rd3`), and `%r14 = %r1 << 2` (`x * sizeof(uint32_t)` — PTX surface coordinates in `.b` mode use **byte** offset on X (`x * 4`) and element index on Y!).
- `embroidery.dll` correspondingly imports `cudaCreateSurfaceObject`, `cudaDestroySurfaceObject`, and `cudaMemcpyToArray`.

**Recommendation for `ptx2msl` & runtime**:
- No general texture sampler or `.texref`/`.surfref` infrastructure is needed at all!
- Implement `cudaCreateSurfaceObject` / `cudaDestroySurfaceObject` / `cudaMemcpyToArray` backed by `MTLTexture` (`rgba32Uint` / `r32Uint` / `r8Unorm` per `cudaChannelFormatDesc`), and handle `sust.b.2d.b32.trap [surf_u64, {x_bytes, y}], {val}` in `ptx2msl` as either a native `texture2d<uint, access::write>` write at `(x_bytes >> 2, y)` OR (even simpler for bindless `.u64` handles) a linear metadata-strided write if `cudaArray`/`MTLTexture` wraps a shared buffer / texture descriptor table in an argument buffer (`ulong surf_u64` -> texture table index or linear backing store + copy-to-texture).

---

### Risk 4: Warp / SIMD-Group Intrinsics (`2,518` Instructions)

`92` `.entry` kernels across **`5` DLLs** execute **`2,518`** warp-level instructions:

| Instruction | Count | Affected DLLs |
|---|---:|---|
| `shfl.sync.bfly.b32` | 1,216 | `DeepFusion.dll`, `dragon.dll`, `gemini.dll`, `multiresreconstruction.dll`, `recon_forte.dll` |
| `shfl.sync.idx.b32` | 400 | `recon_forte.dll` |
| `vote.ballot.sync.b32` | 234 | `recon_forte.dll` |
| `shfl.sync.up.b32` | 222 | `DeepFusion.dll`, `dragon.dll` |
| `bar.warp.sync` | 207 | `DeepFusion.dll`, `dragon.dll`, `multiresreconstruction.dll` |
| `shfl.sync.down.b32` | 177 | `DeepFusion.dll`, `dragon.dll`, `gemini.dll` |
| `vote.sync.ballot.b32` | 26 | `DeepFusion.dll`, `multiresreconstruction.dll` |
| `vote.sync.any.pred` | 24 | `DeepFusion.dll`, `multiresreconstruction.dll` |
| `vote.sync.all.pred` | 12 | `DeepFusion.dll`, `multiresreconstruction.dll` |

Per-DLL breakdown (`92` kernels, `2,518` ops): `recon_forte.dll` (`60` kernels, `1,478` ops), `dragon.dll` (`6` kernels, `366` ops), `DeepFusion.dll` (`15` kernels, `320` ops), `gemini.dll` (`4` kernels, `270` ops), `multiresreconstruction.dll` (`7` kernels, `84` ops). Zero uses of `activemask`, `match.*`, or `redux.*`.

**Recommendation for `ptx2msl`**:
- Apple Silicon GPUs execute **32-thread `simdgroup`s**, matching CUDA's 32-lane warps! Note that Apple Metal requires `[[threads_per_simdgroup]] == 32` to be verified or enforced (no sub-32 SIMD fallback needed on M-series GPUs for general compute kernels).
- Map directly:
  - `shfl.sync.bfly.b32 d|p, a, b, c, m` -> `simd_shuffle_xor(a, b)` (respecting `c` sub-warp clamp `[segmask | maxlane]`, usually `31` / `0x1f`, and returning optional predicate `p`!).
  - `shfl.sync.idx.b32` -> `simd_shuffle(a, b)`
  - `shfl.sync.up.b32` -> `simd_shuffle_up(a, b)` (with inactive-lane clamp `laneid >= b` preserving original `a` if `p` or PTX spec relies on out-of-range identity!)
  - `shfl.sync.down.b32` -> `simd_shuffle_down(a, b)` (checking `c` upper lane bound!)
  - `vote.{ballot.sync,sync.ballot}.b32` -> `uint32_t(simd_ballot(pred)) & membermask` (`simd_vote::vote_t` -> raw 64-bit mask cast to lower 32 bits, masked by the PTX `membermask`!).
  - `vote.sync.any.pred` / `all.pred` -> `bool((uint32_t(simd_ballot(pred)) & membermask) != 0)` / `(uint32_t(simd_ballot(!pred)) & membermask) == 0` (**crucial**: if `membermask != 0xFFFFFFFF`, `simd_any`/`simd_all` across active lanes is NOT identical to masked PTX `vote.sync.*` if lanes outside `membermask` participate; implementing all `vote.sync` ops via `uint32_t(simd_ballot(...)) & mask` preserves exact CUDA semantics!).
  - `bar.warp.sync` -> `simdgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_device)`.

---

### Risk 5: 64-bit & Float Atomics (`267` of `19,938` Ops) + Cross-Threadgroup Forward Progress

Out of `19,938` total `atom`/`red` operations, `19,671` (`98.66%`) are standard 32-bit integer ops (`max.s32`, `exch.b32`, `cas.b32`, `add.u32`, `min/max.u32`, `or.b32`). The remaining **`267` operations** span **`7` kernels** across **`4` DLLs**:

| Opcode | Count | DLL & Kernels |
|---|---:|---|
| `red.add.f32` | 187 | `DeepFusion.dll` `mod_0005` `mesh_fusion::insertPointsKernel` (`85` direct + helpers = `187` transitive) |
| `red.global.add.f32` | 71 | `DeepFusion.dll` `mod_0005` `mesh_fusion::insertPointsSingleKernel` (`34`), `mod_0007` `point_fusion::insertPointsKernel` (`34`), `Mesh.dll` `mod_0000` `multifilterKernel` (`3`) |
| `atom.global.cas.b64` | 8 | `embroidery.dll` `mod_0000` `lanchDrawPolygonMesh` (`4`), `lanchDrawVertices` (`2`), `stitch_glide.dll` `mod_0000` `bf_match_gpu_new` (`2`) |
| `red.global.min.u64` | 1 | `stitch_glide.dll` `mod_0000` `bf_match_gpu_new` (`1`) |

*(Note: No `atom.*.f64` or `red.*.f64` exist anywhere.)*

**Additional critical Apple Silicon GPU concurrency risk (`membar.gl` + `nanosleep.u32` spin-waits)**:
- `membar.gl` appears **`1,970` times** (`1,965` in `DeepFusion.dll` across `37` functions, plus `gemini.dll` `2`, `stitch_glide.dll` `2`, `recon_forte.dll` `1`), and `nanosleep.u32` appears **`36` times** across `6` `thrust::unique` decoupled-lookback kernels (`DeepFusion.dll` + `multiresreconstruction.dll`).
- Why this matters on Metal: Unlike NVIDIA SMs where resident threadblocks time-slice / coexist and CUB's decoupled lookback (`ScanTileState` + `nanosleep.u32`) or `DeepFusion.dll` per-voxel CAS/exch spinlocks rely on inter-threadgroup forward progress, **Apple GPU threadgroups that are not yet scheduled cannot wake up if currently running threadgroups spin indefinitely waiting on a higher-numbered threadgroup (`ScanTileState`) or held voxel lock**.

**Recommendation for `ptx2msl` & runtime**:
1. **`red.{global.}add.f32` (`258` ops)**: Map directly to Metal 3 `atomic_fetch_add_explicit((device atomic_float*)addr, val, memory_order_relaxed)` (supported natively on Apple Silicon `M1`–`M5` in Metal 3.0+).
2. **`atom.global.cas.b64` (`8` ops) & `red.global.min.u64` (`1` op)**: On Metal 3.1+ (`macos-metal3.1`), `atomic_ulong` supports `atomic_compare_exchange_weak_explicit` and `atomic_fetch_min_explicit`; if targeting Metal 3.0, check device capability or emulate `red.global.min.u64` with packed two-32-bit-word locking/CAS. Also notice `embroidery.dll` `lanchDrawPolygonMesh`/`lanchDrawVertices` appear to use `atom.global.cas.b64` for atomic `uint64_t` depth+color z-buffer updates!
3. **`nanosleep.u32` / `thrust::unique` decoupled lookback (`6` kernels)**: Map `nanosleep.u32` to a no-op / yield loop in MSL, **and strongly consider intercepting Thrust/CUB `UniqueAgent` kernels (`DeepFusion.dll`, `multiresreconstruction.dll`) or bounding concurrent threadgroups** (or replacing `thrust::unique` with a two-pass prefix scan) because decoupled lookback assumes block `i` only waits on block `i-1` which runs earlier — while Apple GPUs usually schedule threadgroups in linear ID order, out-of-order/incomplete scheduling under heavy load risks deadlock unless verified or replaced.
4. **`membar.gl` (`1,970` ops)**: Map to `atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device)` (and ensure shared/global pointers participating in lock-acquire/release use `device atomic_*` / coherent fences rather than cached non-coherent loads!). Note `DeepFusion.dll`'s `ld.volatile.u32` (`10,869` ops) in `updatePoint_lock`/`march_cube`/`insertPoints` also relies on bypassing L1 cache (`memory_order_relaxed` atomic loads / coherent fence on Metal).

---

## 6. `gpu_info.dll`, `SceneRenderer.dll`, `DeepFusion.dll` & CUDA 12 Runtime Audit

### 6.1 `gpu_info.dll` Disassembly & GPU/VRAM Detection Mechanism

`gpu_info.dll` (`242,720` B; source paths embedded: `C:\.conan\0bbf87\1\Source\GpuMemoryProviders.cpp`, PDB `gpu_info.pdb`) exports 5 C++ symbols (`namespace ssi`):

- `??4GpuInfo@ssi@@QEAAAEAV01@$$QEAV01@@Z` (`RVA 0x9c10`)
- `??4GpuInfo@ssi@@QEAAAEAV01@AEBV01@@Z` (`RVA 0x9c10`)
- **`?GetAbailableSharedGpuMemory@GpuInfo@ssi@@SAMXZ`** (`RVA 0x1fa30` — *note vendor typo `Abailable`*)
- **`?GetSharedGpuMemory@GpuInfo@ssi@@SAMXZ`** (`RVA 0x1fac0`)
- **`?IsSharedGpuMemoryEnough@GpuInfo@ssi@@SA_NAEBM@Z`** (`RVA 0x1fb50`)

Disassembly (`0x180001660..0x18000248d` and `0x18001fa30..0x18001fb69`):
1. Dynamically loads **`vulkan-1.dll`** (`LoadLibraryA` + `vkGetInstanceProcAddr`) to create a temporary `VulkanMemoryProvider`.
2. **Physical device selection (`0x180001e40`)**: Enumerates `VkPhysicalDevice`s and prefers:
   1. `vendorID == 0x10de` (NVIDIA), else
   2. `"nvidia"` case-insensitive substring in `deviceName`, else
   3. `VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU` (`2`), else device `0`.
3. **Heap partition & shared memory calculation (`0x180002200`)**: Queries `VkPhysicalDeviceMemoryProperties2` (`VK_EXT_memory_budget`) and iterates `VkMemoryHeap` entries, **ignoring all heaps where `flags & 0x1` (`VK_MEMORY_HEAP_DEVICE_LOCAL_BIT`) is set**, summing only **non-device-local (`(flags & 1) == 0`)** system/shared heaps:
   - `GetSharedGpuMemory()` returns `sum(heapBudget or heap.size) * 2^-20` in MiB (`float`).
   - `GetAbailableSharedGpuMemory()` returns `sum(heapBudget - heapUsage) * 2^-20` in MiB (`float`).
   - `IsSharedGpuMemoryEnough(const float& required_mib)` returns `GetAbailableSharedGpuMemory() > required_mib`.

**Porting pitfall**: On Apple Silicon unified memory, stock MoltenVK sets `VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 1` on the unified heap and exposes **no** non-device-local heap, so unmodified `gpu_info.dll` under MoltenVK returns **`0.0f` MiB** and fails memory checks! Our native macOS `gpu_info` replacement must report Apple Silicon unified Metal working-set capacity/headroom directly from `MTLDevice` (`recommendedMaxWorkingSetSize` and `currentAllocatedSize` / `os_proc_available_memory()`).

### 6.2 `SceneRenderer.dll` GPU/VRAM/CUDA/OpenGL Interop Usage

`SceneRenderer.dll` (`4,628,000` B, `0` fatbins) imports **`gpu_info.dll`** (`GetAbailableSharedGpuMemory`, `GetSharedGpuMemory`) and **`11` `cudart64_12.dll` APIs**:

- **Shared GPU memory thunks**: `GlEngine::GetAvailableSharedGpuMemory` (`0x1800b7360`) and `GlEngine::GetTotalSharedGpuMemory` (`0x1800b78c0`) tail-jump directly to `gpu_info.dll`.
- **VRAM query (`GlEngine::GetAvailableGraphicsMemory`, `0x1800b7230`)**: First calls `EnsureNvml()` (`0x1800b6e90`, dynamically loads `nvml.dll`: `nvmlInit_v2`/`nvmlInit`, `nvmlSystemGetDriverVersion`, `nvmlDeviceGetHandleByIndex_v2`/`nvmlDeviceGetHandleByIndex`, `nvmlDeviceGetMemoryInfo`). On NVML failure (or non-NVIDIA), it **falls back directly to CUDA**: `cudaGetDeviceCount` -> `cudaSetDevice(0)` -> `cudaMemGetInfo(&free, &total)` * `2^-20` MiB. (`GlEngine::nvml_get_gpu_memory` at `0x1800bda30` also queries NVML.)
- **Combined GPU memory gate (`GlEngine::CheckGpuMemoryEnough`, `0x1800b5ef0`)**:
  - Reads `avail_vram = GetAvailableGraphicsMemory()` (`0.0f` -> returns `false` immediately!) and `avail_shared = GetAvailableSharedGpuMemory()`.
  - Logs `"check gpu mem availb : %f, shared availb %f"`.
  - Computes `margin = (avail_shared == 0.0f) ? 200.0f : (300.0f + 200.0f)` (`500.0f` MiB when shared is non-zero).
  - Requires `((double)required_bytes * 9.5367431640625e-07) + margin <= (avail_vram + avail_shared)`, else logs `"need gpu memory %f, but availb gpu memeory %f"` and returns `false`.
  - *Implication*: Even if CUDA reports VRAM via `cudaMemGetInfo`, `GetAvailableGraphicsMemory()` MUST be `> 0.0f` (do not return 0 from `cudaMemGetInfo`!) AND `gpu_info` must return generous unified headroom!
- **Driver version (`GlEngine::GetVersion`, `0x1800b7930` -> `GetActiveGpuDriverInfo`, `0x1800b7010`)**: Queries NVML driver version first, falling back on failure to OpenGL `GL_VENDOR` / `GL_VERSION` parsing (regex `NVIDIA\s+(\d+)\.(\d+)`, logging `"GetVersion by OpenGL: vendor=%s driver=%d.%d"`). Either stubbing NVML or handling non-NVIDIA GL strings cleanly ensures `GetVersion` does not misclassify Apple GPU.
- **CUDA capability query (`GlEngine::GetCudaDeviceCount` `0x1800b7370`, `GlEngine::GetCudaDeviceInfo` `0x1800b73a0`, `GlEngine::CudaDeviceReset` `0x1800b6690`)**: Calls `cudaGetDeviceCount` and `cudaGetDeviceProperties_v2(prop, dev)`, zeroing and copying the `256`-byte `prop.name` plus fields at `cudaDeviceProp` offsets `0x120` (8B `totalGlobalMem`), `0x134` (4B), `0x140` (4B `warpSize`), `0x15c` (4B), `0x168` (4B `major`), `0x16c` (4B `minor`), `0x184` (4B `multiProcessorCount`). Report `major=8, minor=9, warpSize=32, totalGlobalMem=<MTLDevice.recommendedMaxWorkingSetSize>, multiProcessorCount=<coreCount>` in `cudaGetDeviceProperties_v2`.
- **CUDA-OpenGL Interop (`D2DManager::register_texture` `0x1801015d0`, `ReleaseCudaTextures` `0x1801013f0`)**:
  - Creates two `GL_TEXTURE_2D` (`0xde1`) `GL_RED` / `GL_FLOAT` (`0x1903` / `0x1406`) textures, reads `GL_TEXTURE_WIDTH` / `GL_TEXTURE_HEIGHT` (`0x1000` / `0x1001`), and registers them with `cudaGraphicsGLRegisterImage(&res, tex, GL_TEXTURE_2D, cudaGraphicsRegisterFlagsWriteDiscard=2)`.
  - Uses `cudaGraphicsMapResources`, `cudaGraphicsSubResourceGetMappedArray`, `cudaGraphicsUnmapResources`, `cudaGraphicsUnregisterResource` (`SceneRenderer.dll` is the **only** binary in the entire app importing `cudaGraphics*`).
  - *Mac port note*: On macOS, OpenGL (`NSOpenGLContext` / CGL) + `IOSurface` or Metal-backed `GL_TEXTURE_2D` (`CVOpenGLTexture` / `CGLTexImageIOSurface2D`) lets `cudaGraphicsGLRegisterImage` wrap an `IOSurface`-backed `MTLTexture` + OpenGL texture name without CPU readbacks (or copy from `MTLTexture`/`cudaArray` at `cudaGraphicsUnmapResources` time!).

### 6.3 `DeepFusion.dll` `gpu_info.dll` & `cudart64_12.dll` Usage

`DeepFusion.dll` imports **`gpu_info.dll`** (`GetAbailableSharedGpuMemory`, `IsSharedGpuMemoryEnough`) and **`36` `cudart64_12.dll` APIs** (zero GL interop). Disassembly of its callers reveals exact thresholds:
- At `0x180052aee` / `0x180052b05` (inside `fusion::mesh_fusion::DeepFusionMesh` path): checks `GetAbailableSharedGpuMemory() > 0.1f`, then checks **`IsSharedGpuMemoryEnough(1224.0f)`** (`0x44990000`).
- At `0x18006be3e` / `0x18006be55` (inside `fusion::point_fusion::DeepFusionPoints` path): checks `GetAbailableSharedGpuMemory() > 0.1f`, then checks **`IsSharedGpuMemoryEnough(1160.0f)`** (`0x44910000`).
- At `0x1800761a7` and `0x18008015f` (`point_fusion` OOM/allocation failure checks): calls `GetAbailableSharedGpuMemory()` and compares `< 1.0f` (`0x3f800000` at `0x180096db8`); if `< 1.0f` MiB remains, returns error code `0x10104` (vs `0x10101`/`0x10103`).

### 6.4 Complete `cudart64_12.dll` Import Surface Across All `12` CUDA-Importing DLLs

Across all `272` PE files, **`12` DLLs** import **`58` unique `cudart64_12.dll` APIs**: the `10` PTX-bearing DLLs plus `SceneRenderer.dll` (`11` APIs) and `rc_super_resolution.dll` (`7` APIs).

| Category | APIs Imported (`58` Total) | Dependent DLL Count / Notable Specifics |
|---|---|---|
| **Fatbin / Registration** (7) | `__cudaRegisterFatBinary`, `__cudaRegisterFatBinaryEnd`, `__cudaUnregisterFatBinary`, `__cudaRegisterFunction`, `__cudaRegisterVar`, `__cudaPushCallConfiguration`, `__cudaPopCallConfiguration` | Core fatbin + symbol registration (`10` PTX DLLs; `caitlyn.dll` lacks `RegisterFunction`/call-config; `__cudaRegisterVar` in `5` DLLs) |
| **Execution / Occupancy** (3) | `cudaLaunchKernel`, `cudaFuncGetAttributes`, `cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags` | `9` launch DLLs; occupancy flags only in `dragon.dll` |
| **Device / Version / Props** (10) | `cudaGetDeviceCount`, `cudaGetDevice`, `cudaSetDevice`, `cudaGetDeviceProperties_v2`, `cudaDeviceGetAttribute`, `cudaDeviceSetLimit`, `cudaSetDeviceFlags`, `cudaDeviceReset`, `cudaDriverGetVersion`, `cudaRuntimeGetVersion` | `cudaDeviceReset` only in `SceneRenderer.dll`; `cudaDeviceSetLimit` / `cudaSetDeviceFlags` only in `multiresreconstruction.dll` |
| **Memory & Unified/Pinned Host** (17) | `cudaMalloc`, `cudaFree`, `cudaMallocPitch`, `cudaMemcpy`, `cudaMemcpyAsync`, `cudaMemcpy2D`, `cudaMemcpy2DAsync`, `cudaMemset`, `cudaMemsetAsync`, `cudaMemcpyToSymbol`, `cudaMemGetInfo`, `cudaHostAlloc`, `cudaFreeHost`, `cudaMallocHost`, `cudaHostRegister`, `cudaHostUnregister`, `cudaHostGetDevicePointer` | `cudaMemcpyToSymbol` only in `recon_forte.dll`; `cudaMallocPitch`/`2D` only in `recon_forte.dll`; `cudaHostRegister`/`Unregister` only in `DeepFusion.dll`; `cudaHostGetDevicePointer` in `DeepFusion.dll` + `multiresreconstruction.dll` |
| **Streams & Events** (8) | `cudaStreamCreate`, `cudaStreamDestroy`, `cudaStreamSynchronize`, `cudaEventCreate`, `cudaEventDestroy`, `cudaEventRecord`, `cudaEventSynchronize`, `cudaEventElapsedTime` | `cudaEvent*` only in `recon_forte.dll` |
| **Synchronization & Errors** (5) | `cudaDeviceSynchronize`, `cudaGetLastError`, `cudaPeekAtLastError`, `cudaGetErrorString`, `cudaGetErrorName` | `10` DLLs check errors; `cudaDeviceSynchronize` in `6` DLLs |
| **Surface / Array** (3) | `cudaCreateSurfaceObject`, `cudaDestroySurfaceObject`, `cudaMemcpyToArray` | Only `embroidery.dll` (`_Z31UnpackRenderTargetSurfaceKernelPKyyyii`) |
| **OpenGL Interop** (5) | `cudaGraphicsGLRegisterImage`, `cudaGraphicsUnregisterResource`, `cudaGraphicsMapResources`, `cudaGraphicsUnmapResources`, `cudaGraphicsSubResourceGetMappedArray` | Only `SceneRenderer.dll` (`D2DManager`) |

---

## 7. Prioritized Implementation Checklist for `ptx2msl` & Metal Runtime

1. **Fatbin & Symbol Loader (`__cudaRegisterFatBinary*`, `__cudaRegisterFunction`, `__cudaRegisterVar`)**:
   - Parse `0xba55ed50` + LZ4 raw block (`flags & 0x2000`), extract canonical `sm_89` PTX, upload initialized `.global` LUT arrays (`cube_pix`, `march_table`, `trans_table`, `reflect_get`, `table`, `SUB_SCALE_TABLE`, `nei_table`, `done_block_count`) into `MTLBuffer`s, and bind writable symbol buffers for `cudaMemcpyToSymbol` (`recon_forte.dll` `speckle0_*_ptr`).
2. **Core PTX -> MSL Translator (`ptx2msl`)**:
   - Target **Metal 3.1 (`macos-metal3.1`)** so `atomic_float` (`red.*add.f32`) and `atomic_ulong` (`atom.global.cas.b64`, `red.global.min.u64`) map cleanly without 32-bit emulation.
   - Support generic pointer lowering (`cvta.to.{global,shared,local}`, `ld.u32`/`st.u32` vs explicit state-space ops), `prmt.b32`, `bfi.b{32,64}`, `lop3.b32`, `popc`/`clz`/`brev`.
   - Implement masked `simdgroup` warp ops (`shfl.sync.{bfly,idx,up,down}.b32`, `vote.*` via `simd_ballot` + `membermask`, `bar.warp.sync`).
   - Support `.f64` via IEEE-754 double-float (`df64`) for `double*` ABI kernels (`gemini.dll`), with optional fast `.f32` simplification for transient `cvt.f64.f32` widening.
   - Support `extern .shared` and automatic device-buffer spill for `.shared >= 32,768` B (`recon_forte.dll` `gpu_compute_curve` at `36,864` B, or optional CUB `DeviceRadixSort` replacement in `dragon.dll` up to `47,360` B).
   - Lower `embroidery.dll`'s `2` `sust.b.2d.b32.trap` instructions (`x_bytes >> 2, y`) backed by `cudaCreateSurfaceObject` / `cudaMemcpyToArray`.
   - Map `membar.gl` (`1,970` ops) to device-scope fences and validate `DeepFusion.dll` / `multiresreconstruction.dll` spin-waits (`nanosleep.u32` / decoupled lookback) against Apple GPU threadgroup forward-progress limits.
3. **`gpu_info` & `cudart` Apple Silicon Compatibility Shims**:
   - Native `gpu_info` must return realistic non-zero unified GPU memory (`> 1224.0` MiB headroom so `DeepFusion.dll` and `SceneRenderer.dll` pass).
   - `cudaMemGetInfo` and `cudaGetDeviceProperties_v2` must both return non-zero unified Metal VRAM/working-set values (`SceneRenderer.dll` requires `GetAvailableGraphicsMemory() > 0` before adding shared memory).
   - Implement `cudaGraphicsGLRegisterImage` / `Map` / `SubResourceGetMappedArray` / `Unmap` via `IOSurface`-backed `MTLTexture` + OpenGL texture sharing (for `SceneRenderer.dll` `D2DManager`).
