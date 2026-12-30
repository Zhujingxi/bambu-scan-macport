# Where Bambu Scan operations can run 10× faster

December 30, 2026 · revision `4e899ba` · Apple M4, 16 GiB · arm64 Metal engine and x86_64 CUDA bridge under Rosetta

## Implementation results

The bridge keeps one dedicated mapping of up to 16 MiB after a successful device sync. Reuse requires the same rounded size and a live connection. A memory query, a new mapping, reset or shutdown reclaims it. The next allocation checks a five-second expiry. Dedicated allocation and release also check memory pressure. Small synchronous fills use the CPU after a stream wait when the stream batch is empty. The limit is 4 KiB and the entire write must fit in the requested allocation.

| Isolated operation | Baseline | Implemented |
| --- | ---: | ---: |
| Allocate, CPU-write and free 4 MiB | 1.534 ms | 0.083 ms |
| Same at 8 MiB | 2.835 ms | 0.159 ms |
| Same at 16 MiB | 8.595 ms | 0.317 ms |
| Synchronous 4 KiB fill | 128.7 µs | 8.3 µs |
| Query a completed event | 7.92 µs | 0.26 µs |
| Query attributes of a registered kernel | 8.24 µs | 0.25 µs |
| Discover PTX in 227 DLLs | 663 ms | 25 ms warm, 701 ms populating the cache |
| Parse 411 kernel layouts | 227 ms | 22 ms |
| Decode 184 raw LZ4 blocks for the audit | 3.76 s | 45 ms |
| Profile 160,000 synthetic records over 64 windows | 2.94 s | 0.137 s |

Bridge comparisons used the original and updated x86_64 Unix clients against the same private Metal engine, with 31 timed allocation cycles and 11 rounds of fills and queries after warmup. Discovery used five timed rounds. The new parser scans each module once and preserves the existing protocol. A comparison across 46 modules matched every parameter offset, size and pointer flag. Discovery and LZ4 tests also matched the original bytes. These measurements cover individual operations. A matched hardware scan is still needed to quantify changes in frame rate or meshing time.

## Original audit at revision `4e899ba`

The remaining sections describe the pre-change code and prototype experiments. Source line references refer to that revision.

These are isolated operation timings from temporary prototypes. The local install supplied 46 PTX modules and 411 kernels. Live scan, meshing and full launch speedups remain unknown. The local logs lacked a recorded scan with bridge timings. To reach 10× for a whole workflow, even a 20× optimization must cover about 95% of its original elapsed time.

## CUDA memory and dispatch

| Workload | Current path | Experiment | Speedup | Condition |
| --- | ---: | ---: | ---: | --- |
| Allocate, CPU-write and free 4 MiB | 1.594 ms | 0.093 ms | 17.1× | Reuse one same-size mapping |
| Same at 8 MiB | 3.036 ms | 0.178 ms | 17.1× | Same |
| Same at 16 MiB | 8.095 ms | 0.354 ms | 22.9× | Same |
| Synchronous 4 KiB fill | 138.7 µs | 5.77 µs | 24.0× | CPU fill of an idle shared buffer after device sync |
| 32 disjoint 4 KiB fills | 4.346 ms | 0.156 ms | 27.9× | Queue all fills, wait once |
| 32 dependent kernel launches | 4.446 ms | 0.275 ms | 16.1× | One stream, only final result consumed by host |

**Allocation reuse.** Each allocation above 2 MiB gets a dedicated slab. Creating it opens, unlinks, sizes and maps a temporary file, registers it with Metal, and passes a descriptor to the client. Freeing it waits for the GPU, then the server drains streams again before unmapping. Repeated CPU writes incur page faults and expensive teardown. In the 16 MiB baseline, median CPU fill and free took 2.80 and 5.23 ms respectively. A separate 8 MiB run measured 5.72 → 0.167 ms (34×), illustrating the variability in fresh mappings. With a GPU fill the 4–16 MiB cycles gained only 1.8–2.8×. Switching to POSIX shared memory alone gave about 2–3× for CPU writes. [Allocator](../wine-dlls/cudart64_12/cudart64_12_unix.c#L684) · [Free](../wine-dlls/cudart64_12/cudart64_12_unix.c#L754) · [Metal mapping](../native/metal-runtime/bs_metal_runtime.mm#L387) · [Teardown](../native/metal-runtime/bs_metal_runtime.mm#L1563)

The experiment retained one mapping per tested size. A production pool needs a byte cap, client ownership, completed GPU work, invalidation of old pointer translations, and reclamation on memory pressure, reset and disconnect. The existing harness checks available memory after freeing dedicated buffers and unregistering host memory. Retaining 16 MiB indefinitely would fail those checks. A first trial could limit reuse to a single 4 MiB slab and reclaim before memory reporting. [Memory checks](../tests/cudart_harness/cudart_test.cpp#L829) · [Array initialization](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1631) · [Host shadow buffers](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1816)

**Small fills.** The current synchronous path submits a Metal blit and blocks. For a small CPU-accessible span with no pending work, the prototype took the lock, translated the pointer, synchronized through the real engine, then used CPU `memset`. Test the crossover by size. Keep fills ordered in the GPU batch when preceding kernels are pending or the call is asynchronous. Validate the full span and propagate synchronization errors. [Bridge](../wine-dlls/cudart64_12/cudart64_12_unix.c#L893) · [Blit](../native/metal-runtime/bs_metal_runtime.mm#L2177)

**Batching.** The bridge already batches up to 64 operations or 128 KiB. Each blocking flush commits and waits. The kernel test incremented all 1,024 words of the same shared buffer on every dispatch. Both schedules produced the expected values. The speedup requires a sequence with no intermediate CPU observation, timing event, GL handoff or cross-stream dependency requiring the wait. Count avoidable boundaries before changing scheduling. A caller's explicit synchronization must retain its semantics. [Batching](../wine-dlls/cudart64_12/cudart64_12_unix.c#L405) · [Launch](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1292) · [Commit](../native/metal-runtime/bs_metal_runtime.mm#L2227)

## Repeated calls with known state

These experiments give upper bounds. The test supplied the idle or completed state and used a single registered kernel. Production bookkeeping and invalidation would add time.

| Call | Current | Ideal local path | Opportunity |
| --- | ---: | ---: | --- |
| 4 KiB host upload | 3.90 µs | 0.087 µs | Skip a redundant idle device wait |
| 64 × 64 byte upload | 6.15 µs | 0.095 µs | Same, dense rows |
| 64 × 64 byte array upload | 6.24 µs | 0.100 µs | Same, mapped array |
| 4 KiB arena allocate, write and free | 6.10 µs | 0.098 µs | Same, previously synchronized arena |
| Repeated device sync | 5.44 µs | 0.010 µs | Acknowledged idle generation |
| Repeated function attributes | 8.57 µs | 0.015 µs | Cache the first successful response for a registered kernel |
| Query an already completed event | 8.45 µs | 0.007 µs | Remember completion until the event is recorded again |

- Empty local queues can coexist with submitted GPU work. Track submitted and completed operations including event markers and stream waits. The engine currently shares the default stream and device sync spans clients. Skipping an IPC call requires authoritative completion and connection state. Existing regression tests also expect errors from sync requests to reach callers. [Flush logic](../wine-dlls/cudart64_12/cudart64_12_unix.c#L422) · [Engine sync](../native/metal-runtime/bs_metal_runtime.mm#L1786) · [Error tests](../tests/cudart_offline/regression.c#L175)
- The same redundant wait can affect linear copies, 2D copies, array uploads, frees and host unregister. A 4 MiB upload gained 1.21×. Queuing 32 dense 4 KiB device-to-device 2D copies through the existing linear blit path gained 1.59× with a final sync. Preserve overlap and row ordering. [Linear](../wine-dlls/cudart64_12/cudart64_12_unix.c#L807) · [2D](../wine-dlls/cudart64_12/cudart64_12_unix.c#L879) · [Arrays](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1694)
- Cache attributes per registered kernel and completed events per recording. Invalidate on re-registration, re-record, destruction, client reset or lost connection. The first attribute query may prepare a pipeline. Free memory is dynamic, though the GPU core count queried through IOKit on every memory request is stable for the device. [Attributes](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1369) · [Events](../wine-dlls/cudart64_12/cudart64_12_unix.c#L1513) · [Memory query](../native/metal-runtime/bs_metal_runtime.mm#L1518)

## Launch and shader preparation

| Stage | Baseline | Prototype | Scope |
| --- | ---: | ---: | --- |
| Discover and decode PTX in 227 DLLs | 637 ms | 23.6 ms | 27× on a warm filesystem, about 0.61 s saved |
| Reconstruct 411 kernel parameter layouts | 238 ms | 0.019 ms | Local decode of prepacked layouts only, excluding transport |

**Cache extracted PTX.** Each launch scans DLLs before asking the engine to precompile. The prototype compared the DLL inventory, inode, size and change time against an in-memory manifest, read 59.8 MB of cached PTX, and verified each digest. All 46 module payloads matched fresh extraction byte for byte. Persist the manifest with an extractor version, detect changed files during reads and fall back to extraction on mismatch. Include cache construction and manifest loading in a launch benchmark. [Discovery](../native/metal-runtime/bambuscan_ptx_compile.mm#L147) · [Launcher](../macos-app/WineManager.swift#L514)

**Send parameter layouts with registration.** The bridge starts searching from the beginning of the PTX for every kernel. Rust already produces the offsets and sizes. They matched for all 411 kernels. The bridge treats any eight-byte argument as a possible address, which differed from the Rust pointer flag for 60 parameters. Preserve the bridge rule when converting layouts. The trial decoded 37,248 bytes already in memory. A versioned registration response needs bounds checks and compatibility with older clients. [Current parser](../wine-dlls/cudart64_12/cudart64_12_unix.c#L539) · [Rust output](../crates/ptx2msl/src/ffi.rs#L9) · [Response](../native/metal-runtime/bs_metal_runtime.mm#L1657) · [Wire format](../include/bambuscan_protocol.h#L169)

**Time to first window.** The launcher waits for the full precompile and requires prepared modules. Even with an archive the engine builds libraries from source. A trace of first-use times could identify work to defer until after launch. This changes when compilation costs and errors surface. Measure first window, first frame and first mesh separately. A serial pass through the existing Rust translation cache already took 4.54 s to populate and 0.36 s to reload. Those figures exclude Metal compilation. [Startup](../macos-app/WineManager.swift#L502) · [Library creation](../native/metal-runtime/bs_metal_runtime.mm#L787) · [Precompile contract](../native/metal-runtime/bs_metal_runtime.mm#L1303)

## Developer tools

- **PTX audit decompression, 75×.** Native LZ4 block decoding took 44 ms versus 3.30 s in Python over 184 blocks, with identical 239 MB of output. Keep size and format checks and a portable fallback. The app already has native code for extraction. [Decoder](../tools/ptx_audit.py#L75)
- **Multi-scan profiler, 20× at 64 windows.** Each window reads the entire trace again. On 160,000 synthetic records, routing intervals to intersecting windows in one pass took 145 ms versus 2.92 s. At 32 windows the gain was 9.8× and at eight it was 3×. One continuous window was faster with the original path. The prototype buffered rows and compared timeline state, text and HTML. Production should stream to bounded accumulators and preserve per-process coverage, overlap, partial tails and truncation. [Window loop](../tools/scan_profile/live_profile.py#L73) · [Ingestion](../tools/scan_profile/profile_report.py#L233)

## Remaining candidates and limits

| Path | What to measure before investing |
| --- | --- |
| [Bridge lock](../wine-dlls/cudart64_12/cudart64_12_unix.c#L159) and [socket](../include/bambuscan_unix_ipc.h#L221) | The global bridge lock spans blocking replies. The offline test delayed competing queries by roughly 7–9 ms with an artificial server delay. Check real lock overlap before splitting submission and completion. The IPC client also serializes requests. |
| [Preview upload](../wine-dlls/cudart64_12/cudart64_12.c#L1194) and [unmap](../wine-dlls/cudart64_12/cudart64_12.c#L1363) | Unmap synchronizes the stream, which can upload a dirty image, then uploads writable images again. Track uploads per image generation, including writes through other paths. Eliminating one duplicate gives at most 2× for a pair. Measure full readbacks on maps lacking WriteDiscard and device waits separately. |
| [Shader arithmetic](../crates/ptx2msl/src/soft_fp64.rs#L292) and [locks](../crates/ptx2msl/src/emit.rs#L591) | 51 entry bodies directly call software FP64 helpers, three call 64-bit atomics and nine kernels report lock use. Rank by GPU time and contention. Static counts exclude indirect helper calls and give no execution frequency. Preserve numerical and atomic semantics. |
| [Metal scratch and residency](../native/metal-runtime/bs_metal_runtime.mm#L2082) | 59 kernels request local storage and five spill shared memory. Scratch over 4 MiB is allocated per dispatch. Reuse with full GPU writes at 8–64 MiB gave 1.9–2.7× in a Metal blit test. Measure resource binding after encoder switches and scratch lifetimes across concurrent streams. |
| [Texture processing](../wine-dlls/rc_super_resolution/rc_super_resolution_unix.c#L86) and [Metal execution](../native/sr-runtime/bs_sr.mm#L636) | For 2,048² RGB input, the Unix bridge took 24.2 ms for denoising and 62.3 ms for 2× upscaling. Direct native requests took 6.90 and 17.88 ms with matching output checksums. Removing all bridge cost would give about 3.5× at these sizes. Shared buffers could still save substantial time. |
| [USB](../wine-dlls/wineusb/unixlib.c#L280), [Wi-Fi](../native/wlan-runtime/bs_wlan.m#L616), [OpenMP](../wine-dlls/vcomp140/vcomp140.c#L1), [viewport](../macos-app/WineManager.swift#L486) | USB already queues asynchronous transfers. Measure completion backlog and frame gaps on hardware. Time Wi-Fi discovery separately from capture. Check meshing worker utilization and GPU viewport stalls on saved projects. The launcher already disables Mesa threading for per-point queries. |
| [Backups](../macos-app/ProjectBackup.swift#L186), [installer](../macos-app/NSISExtractor.swift#L342), [scan metrics](../macos-app/ScanMetrics.swift#L187) | Backups already try filesystem cloning. Installer inflation is chunked and scan metrics use bounded reverse reads. No measured 10× opportunity emerged in these paths. |

## Measurement and verification

The bridge experiments used optimized builds, a private Unix socket and the real native engine. Timing started in the Unix bridge, excluding Windows API dispatch. Allocation sweeps used medians of 31 cycles after warmup, with writes across the whole buffer and checks on each 16 KiB page. The other bridge comparisons used 11 alternating timed rounds after warmup. Shader discovery used eight passes. Layout comparison used eight passes and the developer tool comparisons used three runs. Texture timings used 11 calls after warmup. The multi-window profiler test used disjoint intervals with frames covering roughly three quarters of each interval. The single-window test used continuous frame coverage.

For live validation, use the [existing profiling workflow](../README.md#scanner-tests-and-profiling) with matched scans. Capture p50 and p95 frame gaps, blocking batches, device and stream wait time, and overlapping lock waits. Add allocation sizes, reuse distances, fill sizes and whether work was in flight to identify eligible calls. Keep scan mode, frame counts, tracking failures and mesh quality comparable. Recheck final timing with tracing disabled. Gains from avoiding the same wait overlap.
