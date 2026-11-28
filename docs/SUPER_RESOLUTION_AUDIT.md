# Super-Resolution Binary & Caller Audit (`rc_super_resolution.dll` & `btm_texture_map.dll`)

Audit target:
- `~/Library/Application Support/BambuScan/ExtractedApp/rc_super_resolution.dll` (87,584 bytes, PE32+ x86-64, ImageBase `0x180000000`, PDB `C:\.conan\1bd35d\1\build\Release\rc_super_resolution.pdb`, source `C:\.conan\9b97e0\1\rc_image_restorationImpl.cpp`)
- `~/Library/Application Support/BambuScan/ExtractedApp/btm_texture_map.dll` (sole importer/caller of `rc_super_resolution.dll` across all 240+ files in `ExtractedApp`)
- `~/Library/Application Support/BambuScan/ExtractedApp/models/G1/image_HQ.model` (47,751,692 bytes)
- `~/Library/Application Support/BambuScan/ExtractedApp/models/G2/image_HQ.model` (59,092,460 bytes)

---

## 1. Exported MSVC x64 C++ Symbols (`rc_super_resolution.dll`)

`rc_super_resolution.dll` exports exactly 12 symbols (`Base = 1`, `NumberOfFunctions = 12`, `NumberOfNames = 12`):

| Ord | RVA | Exported Mangled Name | Demangled C++ Signature |
|---:|---|---|---|
| 1 | `0x1310` | `??0NAFNet@IR@@QEAA@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z` | `public: IR::NAFNet::NAFNet(std::string const &)` |
| 2 | `0x1380` | `??0NAFNet@IR@@QEAA@XZ` | `public: IR::NAFNet::NAFNet(void)` |
| 3 | `0x6c60` | `??0ResrGan@SR@@QEAA@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z` | `public: SR::ResrGan::ResrGan(std::string const &)` |
| 4 | `0x6cd0` | `??0ResrGan@SR@@QEAA@XZ` | `public: SR::ResrGan::ResrGan(void)` |
| 5 | `0x14d0` | `??1NAFNet@IR@@QEAA@XZ` | `public: IR::NAFNet::~NAFNet(void)` |
| 6 | `0x6d20` | `??1ResrGan@SR@@QEAA@XZ` | `public: SR::ResrGan::~ResrGan(void)` |
| 7 | `0x15b0` | `??4NAFNet@IR@@QEAAAEAV01@AEBV01@@Z` | `public: IR::NAFNet & IR::NAFNet::operator=(IR::NAFNet const &)` |
| 8 | `0x15b0` | `??4ResrGan@SR@@QEAAAEAV01@AEBV01@@Z` | `public: SR::ResrGan & SR::ResrGan::operator=(SR::ResrGan const &)` |
| 9 | `0x16d0` | `?init@NAFNet@IR@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z` | `public: void IR::NAFNet::init(std::string const &)` |
| 10 | `0x6d60` | `?init@ResrGan@SR@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z` | `public: void SR::ResrGan::init(std::string const &)` |
| 11 | `0x1700` | `?process@NAFNet@IR@@QEAAXPEBEPEAEHH@Z` | `public: void IR::NAFNet::process(uint8_t const *, uint8_t *, int, int)` |
| 12 | `0x6d90` | `?process@ResrGan@SR@@QEAAXPEBEPEAEHH@Z` | `public: void SR::ResrGan::process(uint8_t const *, uint8_t *, int, int)` |

Note: Exports 7 and 8 share RVA `0x1800015b0` via MSVC ICF/COMDAT folding (`movups xmm0, [rdx]; mov rax, rcx; movups [rcx], xmm0; ret`), directly confirming identical 16-byte class layout.

---

## 2. Class Layouts, MSVC `std::string` ABI & Calling Conventions

### 2.1 Public Wrapper Class Layout (`sizeof == 16`)
Both `IR::NAFNet` and `SR::ResrGan` use an identical 16-byte pimpl wrapper layout:
- `+0x00` (8 bytes): `Impl *impl` (`NAFNetImpl*` or `ResrGanImpl*`)
- `+0x08` (1 byte): `bool initialized` (copied from `impl->initialized` after `init()`)
- `+0x09..0x0F` (7 bytes): tail padding (confirmed by `0x1800015b0`: `movups xmmword ptr [rcx], xmm0` copying 16 bytes, and `btm_texture_map.dll` reading `byte ptr [rbp - 0x38]` for `this` at `[rbp - 0x40]`).

Internal `Impl` sizes (for reference; our replacement isolates state out-of-line in a mutex-protected hash map keyed by `this`):
- `NAFNetImpl` (`0x30` = 48 bytes allocated at `0x18000132e`):
  - `+0x00`: `nvinfer1::IExecutionContext *context`
  - `+0x08`: `nvinfer1::ICudaEngine *engine`
  - `+0x10`: `cudaStream_t stream`
  - `+0x18`: `void *d_input` (`cudaMalloc` `0x3000000` = 48 MiB)
  - `+0x20`: `void *d_output` (`cudaMalloc` `0x3000000` = 48 MiB)
  - `+0x28`: `bool initialized`
- `ResrGanImpl` (`0x18` = 24 bytes allocated at `0x180006c7e`):
  - `+0x00`: `nvinfer1::IExecutionContext *context`
  - `+0x08`: `nvinfer1::ICudaEngine *engine`
  - `+0x10`: `bool initialized`

### 2.2 MSVC x64 `std::string` (`_Bxty` SSO, `sizeof == 32`)
Confirmed in both `rc_super_resolution.dll` (`0x180004907..0x180004915`) and `btm_texture_map.dll` (`0x1800b910d..0x1800b917d`):
- `+0x00` (16 bytes): `union { char _Buf[16]; char *_Ptr; }`
- `+0x10` (8 bytes): `size_t _Mysize`
- `+0x18` (8 bytes): `size_t _Myres`
- SSO rule: if `_Myres <= 0xF` (15), string bytes live inline at offset `0x00` (`_Buf`). If `_Myres > 0xF`, offset `0x00` holds `char *_Ptr` to a heap buffer.

### 2.3 Microsoft x64 Calling Convention (`ms_abi`)
- `RCX`: `this`
- `RDX`: arg1 (`const std::string&` or `const uint8_t *src`)
- `R8`: arg2 (`uint8_t *dst`)
- `R9`: arg3 (`int width`, in `R9D`)
- `[RSP + 0x28]` (at call site; callee `[RSP + 0x28]` before prologue pushes): arg4 (`int height`)
- Constructors (`??0...`) and `operator=` (`??4...`) MUST return `this` in `RAX` (verified at `0x180001365`, `0x1800013bc`, `0x180006cb5`, `0x180006d0c`, `0x1800015b3`).
- `XMM6..XMM15`, `RBX`, `RBP`, `RDI`, `RSI`, `R12..R15` are callee-saved; `RAX`, `RCX`, `RDX`, `R8..R11`, `XMM0..XMM5` are caller-saved.

---

## 3. Verified `init` and `process` Semantics

### 3.1 `init(const std::string &model_path)` GPU Dispatch
Disassembly of `NAFNetImpl::init` (`0x1800048a0`) and `ResrGanImpl::init` (`0x180006fd0`) shows identical GPU-family path rewriting:
1. Calls `cudaGetDeviceProperties_v2(&prop, 0)`.
2. Inspects `prop.major` (`[rbp+0x348]`, offset `0x168` in `cudaDeviceProp`) and `prop.name[7]` (`[rbp+0x1e7]`, checking `'G'` `0x47` in `"NVIDIA GeForce ..."`):
   - `prop.major >= 8` (Ampere+): splits `dir/file` at the last `/` or `\` and inserts `/G2/` (e.g. `models/image_HQ.model` -> `models/G2/image_HQ.model`).
   - `prop.major < 8 && prop.name[7] == 'G'`: inserts `/G1/` (`models/G1/image_HQ.model`).
   - Otherwise: sets `initialized = false` and returns without loading TensorRT.
3. Deserializes the TensorRT engine via `nvinfer_10.dll!createInferRuntime_INTERNAL`.

### 3.2 `process(const uint8_t *src, uint8_t *dst, int width, int height)` Parameter Order, Channels, Scale Factor & Tiling
Verified directly from **both** `rc_super_resolution.dll` and `btm_texture_map.dll`:

- **Parameter order (`PEBE, PEAE, H, H`)**:
  - `arg1 (RDX)` = `const uint8_t *src`
  - `arg2 (R8)` = `uint8_t *dst`
  - `arg3 (R9D)` = **`width` (`cols`)**
  - `arg4 ([RSP+0x28])` = **`height` (`rows`)**
  - Proof in `NAFNetImpl::process` (`0x180005fd0..0x18000611e`):
    - `0x180005bd0` outer loop iterates `0 .. arg5` (`height`), inner loop iterates `0 .. arg4` (`width`), advancing `src` by `arg4 * 3` bytes per row (`0x180005ceb`).
    - Sets `"input"` shape `nvinfer1::Dims4` at `[rbp-0x10]` to `{nbDims=4, d[0]=1, d[1]=3, d[2]=arg5 (H), d[3]=arg4 (W)}`.
  - Proof in `ResrGanImpl::process` (`0x180007af0..0x180007b58`):
    - Constructs `cv::Mat(rows=arg5, cols=arg4, type=CV_8UC3 (0x10), data=src)`.
  - Proof in `btm_texture_map.dll`:
    - At `0x1800b95a5..0x1800b95c6`: loads `Mat.rows` (`[rbp+0x158]`) into `[rsp+0x20]` (5th arg = `height`) and `Mat.cols` (`[rbp+0x15c]`) into `r9d` (4th arg = `width`) before calling `SR::ResrGan::process`.
    - At `0x1800b9af2..0x1800b9b1a`: loads `tex.cols` (`+0x24`) into `r9d` (`width`) and `tex.rows` (`+0x20`) into `[rsp+0x20]` (`height`) before calling `IR::NAFNet::process`.

- **Channel count & order**:
  - Both classes process packed **3-channel `CV_8UC3` (`uint8_t`, 3 bytes/pixel, tight stride `width * 3`)** in OpenCV **BGR** order:
    - `IR::NAFNet::process`: converts packed BGR `[0..255]` -> NCHW FP32 RGB `/ 255.0f` (`B`->plane 2, `G`->plane 1, `R`->plane 0 at `0x180005d60`), runs TensorRT (`"input"` -> `"output"`), converts NCHW FP32 RGB -> `CV_8UC3` RGB (`* 255.0f`), then calls `cv::cvtColor(..., 4 /* COLOR_RGB2BGR */)` at `0x180005ab9` back to **BGR**.
    - `SR::ResrGan::process`: converts `CV_8UC3` BGR -> `CV_32FC3` BGR (`alpha = 1/255.0`), packs tile into NCHW FP32 (`"images"`), unpacks output NCHW FP32 -> `CV_32FC3` BGR, and converts back via `convertTo(CV_8UC3, 255.0)` at `0x180008720` (`memcpy(dst, data, 12 * W * H)`).

- **Scale Factor, In-Place Behavior & Tiling**:
  - **`IR::NAFNet` (`scale = 1x`)**:
    - Output dimensions are `(width, height)`, buffer size `width * height * 3` bytes.
    - **Caller in-place behavior**: `btm_texture_map.dll` (`0x1800b9b07..0x1800b9b1a`) passes **`dst == src`** (`r8 = rdx`) and skips textures where `width < 48 || height < 48` (`0x30`). Any replacement MUST safely support `src == dst` aliasing.
    - `rc_super_resolution.dll` also runs `IR::NAFNetImpl::evaluateDenoising` (`0x1800041d0`) on `64x64` resized grayscale gradients; if edge difference exceeds `0.02`, it falls back to copying `src`.
  - **`SR::ResrGan` (`scale = 2x`)**:
    - Output dimensions are **`(2 * width, 2 * height)`**, buffer size `(2 * width) * (2 * height) * 3 = 12 * width * height` bytes.
    - Proof in `rc_super_resolution.dll`: `ResrGanImpl::process` (`0x180007cd2..0x180007ce6`) creates `2*H x 2*W` `CV_32FC3`; `ResrGanImpl` inference helper (`0x180006e6e..0x180006e7b`) allocates `4 * in_bytes` (`(2*tile_h)*(2*tile_w)*3*sizeof(float)`); `0x180008725` copies `12 * W * H` bytes to `dst`.
    - Proof in `btm_texture_map.dll`: `0x1800b94ea..0x1800b950a` allocates `2*rows x 2*cols CV_8UC3` destination before `ResrGan::process`, and `0x1800b95d0..0x1800b95e4` doubles both texture dimension fields (`add eax, eax`) immediately after `ResrGan::process`.
    - Tiling inside `ResrGanImpl::process` (`0x180007c96..0x180008347`): processes `256 x 256` tiles (`ceil(H/256) x ceil(W/256)`) with `10`-pixel overlap (`-10` / `+10`), cropping the central non-overlapped `2x` region into the `2H x 2W` output `cv::Mat`.

---

## 4. Caller Audit (`btm_texture_map.dll`)

`btm_texture_map.dll` is the **only** binary in `ExtractedApp` importing `rc_super_resolution.dll`, inside `?view_editing_back@BTM_TEXTURE_MAP@TextureMap@@QEAAHH@Z`:

| IAT RVA | Callsite VA(s) | Export | Usage in `btm_texture_map.dll` |
|---|---|---|---|
| `0x15fbf8` | `0x1800b916f` | `SR::ResrGan::ResrGan(const std::string&)` | Mode `[rbp+0x500] == 1`: passes `"models/image_HD.model"` (len 21, heap string) |
| `0x15fbf0` | `0x1800b95c6` | `SR::ResrGan::process` | Pre-pads odd width/height to even (`copyMakeBorder` 1px), allocates `2*H x 2*W CV_8UC3`, calls `process(src, dst, W, H)`, doubles texture width/height |
| `0x15fc00` | `0x1800b99c4`, `0x180152e2a`, `0x180159aa8` | `SR::ResrGan::~ResrGan()` | Normal loop exit + EH unwind thunks |
| `0x15fc08` | `0x1800b9a3a` | `IR::NAFNet::NAFNet(const std::string&)` | Mode `[rbp+0x500] == 2`: passes `"models/image_HQ.model"` (len 21, heap string) |
| `0x15fc18` | `0x1800b9b1a` | `IR::NAFNet::process` | Skips if `W < 48 \|\| H < 48`; calls `process(data, data, W, H)` **in-place** |
| `0x15fc10` | `0x1800b9b68`, `0x180152e30`, `0x180159ac8` | `IR::NAFNet::~NAFNet()` | Normal loop exit + EH unwind thunks |

Note: `ExtractedApp/models/` ships `G1/image_HQ.model` and `G2/image_HQ.model` (NAFNet), while `image_HD.model` is not bundled in `ExtractedApp/models/`. Our replacement handles both `BS_SR_MODEL_NAFNET` (`1x`) and `BS_SR_MODEL_RESRGAN` (`2x`) natively on Metal/CPU without requiring TensorRT `.model` files.

---

## 5. TensorRT `.model` Binary Header Structure

Both `models/G1/image_HQ.model` and `models/G2/image_HQ.model` are serialized TensorRT 10.8.0.43 (`?tensorrt_version_10_8_0_43@@3HA` in `nvinfer_10.dll`) plan containers (`ftrt`):

| Offset | Size | `G1/image_HQ.model` | `G2/image_HQ.model` | Meaning |
|---|---:|---|---|---|
| `0x00` | 4 | `"ftrt"` (`0x74727466`) | `"ftrt"` (`0x74727466`) | TensorRT serialized file magic |
| `0x04` | 4 | `0` | `0` | Flags / reserved |
| `0x08` | 8 | `2` | `2` | Format / section header version |
| `0x10` | 8 | `47,751,692` (`0x02d8a20c`) | `59,092,460` (`0x0385adec`) | Total engine file byte length |
| `0x18` | 4 | `0a 08 00 2b` (`10.8.0.43`) | `0a 08 00 2b` (`10.8.0.43`) | Packed TensorRT version `10.8.0.43` |
| `0x1C` | 4 | `"qtrt"` | `"qtrt"` | TensorRT engine magic |
| `0x20` | 8 | `"NGNE\0\0\0\0"` | `"NGNE\0\0\0\0"` | Engine graph/kernels tag |
| `0x28` | 8 | `0x50` (80) | `0x50` (80) | Offset of `ptrt` engine plan |
| `0x30` | 8 | `0x008a13e6` (9,049,062) | `0x013785b2` (20,415,922) | Engine plan payload size |
| `0x38` | 8 | `"THGW\0\0\0\0"` | `"THGW\0\0\0\0"` | Weights section tag |
| `0x40` | 8 | `0x008a1438` | `0x01378608` | Weights section offset |
| `0x48` | 8 | `0x024e8dd0` (38,702,544) | `0x024e27e0` (38,676,448) | Weights payload size |
| `0x50` | 4 | `"ptrt"` | `"ptrt"` | Plan runtime header |

Embedded graph nodes inside `NGNE` confirm a NAFNet U-Net architecture (`encoders.0..3`, `middle_blks`, `decoders.0..3`, `sca` Simplified Channel Attention, `sg` SimpleGate, `downs`, `ups`) with bindings `"input"` and `"output"`, containing compiled PTX `.target sm_86` and `sm50_` / `Ampere_hmma_fp16_traits` kernels.

---

## 6. Native Replacement Architecture Summary

- `native/sr-runtime/libbs_sr.a`: Apple Silicon `arm64` Objective-C++ runtime exporting `bs_sr_handle_request` for `BS_CMD_SR_INIT (70)`, `BS_CMD_SR_PROCESS (71)`, `BS_CMD_SR_DESTROY (72)`.
  - `metal` mode (`BAMBUSCAN_SR_MODE=metal`, default): `MTLBuffer` Unified Memory (`storageModeShared`) bilateral-gated residual denoiser + contrast pass for `NAFNet` (`1x`), and `MPSImageLanczosScale` + gradient-aware edge-directed anti-ringing residual compute kernel for `ResrGan` (`2x`).
  - `fallback` mode (`BAMBUSCAN_SR_MODE=fallback`): deterministic CPU bilateral denoiser + unsharp detail pass (`1x`) and separable Lanczos-3 + edge-preserving sharpen (`2x`).
- `wine-dlls/rc_super_resolution/`: PE64 `rc_super_resolution.dll` (all 12 MSVC x64 mangled symbols via `ms_abi` + `.def` aliasing, out-of-line mutex-protected instance table keyed by `this`, full MSVC SSO `std::string` parsing) + Mach-O `rc_super_resolution.so` Wine Unixlib bridging to `bambuscan-engine` via `bambuscan_unix_ipc.h`.
- `wine-dlls/nvinfer_10/nvinfer_10.dll`: defensive PE64 stub exporting `createInferRuntime_INTERNAL` returning `nullptr`.
