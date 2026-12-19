# NativeMetal V2 (Mali) — PLJ110 direct Metal line

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156：** 下文修订号 2103 与 r96/r2084 记录为历史。r2156 GPU 3286/3286 完成，presented 约 38.8 fps（活跃窗），fence 解耦已进镜像，滑动验收未过。

Current plugin revision (2026-12-15): **2103** (`plj110/kernel/generated/plj110_render_external_manifest.h`);
the r2083 / r2084 records below are historical device runs. iOS 27 builds go through `./plj110` ([plj110/build/PLJ110.md](../../build/PLJ110.md)).

## r96 / r2084：真机卡顿与着色器缓存（2026-12-15）

r96 在 1.665 秒激活 r2084，21.276 秒 SpringBoard 查到该版本。用户反馈交互更卡。
下表汇总各自约 96 秒的 USB 日志，不是相同操作的 A/B，也不是实测屏幕帧率。

| 日志计数或耗时 | r93 / r2083 | r96 / r2084 |
| --- | ---: | ---: |
| 软件呈现次数（各 47 个 `METRICS frames` 窗口） | 2,839 | 4,027 |
| swap 到呈现结束 ≥17 ms（`METRICS latency` 分桶） | 6 | 5 |
| 异步队列入队至完成最大值（已记录窗口） | 18.224 ms | 17.205 ms |
| 纹理分配失败（backboardd / iconservicesagent） | 28 / 1 | 2 / 9 |
| 着色器缓存初始化 I/O 失败 | 0 | 6 |

r96 的一个长样本（2,521.9 ms）与 35.431–37.950 秒的熄屏区间重叠；
其余窗口最大 19.1 ms。队列计时不含提交前的等待或编译，呈现计时也不反映
应用迟迟未交帧，不能用这些数字排除交互卡顿。

**本轮之后的主机修复。** r96 的 `backboardd`、`SpringBoard`、`cameracaptured`
等 6 个进程报 `cache=off`。`-21` 是编译器的 `PLJ110NMC_ERR_IO`，此处对应
`plj110nm_cache_open` 初始化用户目录下的 `v3` 失败，不是系统 errno。
[缓存目录处理](cpp/air-to-nir/src/plj110nm_cache_dirs.hpp)改为先创建缺失的末级目录，
只在父目录确实缺失时向上查找，并重试被中断的调用。权限拒绝或路径被普通文件
占用仍会失败。两种可复现的误失败已在 Mac 排除，日志没有记录本机失败时的
errno，尚未验证 r96 的缓存是否会恢复或卡顿是否改善。

在本目录下用 macOS 命令行工具单独验证缓存目录，无需 Mesa 或 GPU：

```sh
cd cpp
testdir=$(mktemp -d)
clang++ -std=c++20 -O1 -Wall -Wextra -Werror -Wl,-dead_strip \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Iinclude -Iair-to-nir/include -Iair-to-nir/src tests/test_plj110nm_cache_dirs.cpp \
  air-to-nir/src/plj110nm_cache.cpp -o "$testdir/cache-dirs" && "$testdir/cache-dirs"
```

## 24A446：2D 颜色视图与自动堆

`backboardd` 对 110×14、170×72、170×74 的 RGBA16Float 2D 视图报告
`invalid argument: view usage`，相邻的根纹理记录均为 `usage=0x10005`。
[视图和堆布局](objc/PLJ110NMV2TextureUsage.h)只把 BGRA8Unorm / RGBA16Float 的 **2D、0x10005**
映射为规划器的 ShaderRead | RenderTarget；不改对外 usage，不泛化到其他位、类型或格式。
Rust 仍会拒绝未经转换的私有位。这能解释这些视图被拒，不能据此判定壁纸过曝或新增失败已修好。

本目录下的主机验证（不需要 GPU；要求已安装 Apple 命令行工具和 Rust）：

```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export CARGO_TARGET_DIR="$PWD/rust/target"
cargo build --offline --locked --manifest-path rust/Cargo.toml -p plj110nm-ffi &&
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -fblocks -Iobjc -fsanitize=address,undefined \
  tools/tests/test_heap_layout_host.mm -framework Foundation -framework Metal \
  "$CARGO_TARGET_DIR/debug/libplj110nm_ffi.a" -o "$CARGO_TARGET_DIR/heap-test" &&
"$CARGO_TARGET_DIR/heap-test"
cargo test --offline --locked --manifest-path rust/Cargo.toml -p plj110nm-plan backboard_color_targets
```

## Objective-C++ 前端：回调与编译线程

只借鉴 UniXNU NativeMetal 的两项前端策略，未引入 Adreno 数据结构或提交路径。

- [按需创建集合](https://github.com/UniXNU/NativeMetal/commit/2312695f465792408f33f78657f2c9741f74608e)：
  回调数组在持锁注册时才分配。没有 scheduled 回调时仍通知等待者，但不投递空任务。
  IOSurface 回写即使是唯一回调，也要在客户完成回调读取之前执行。
- [复用大栈线程](https://github.com/UniXNU/NativeMetal/commit/078fad79b2123d9fb2c809a9a027bb40c7a35a01)：
  PLJ110 只有一个 MSL 服务，不能直接套用多服务并行。首次缓存未命中才启动一个串行线程，
  每个请求同步交接、独立释放临时对象，空闲时阻塞。每个启动过线程的进程保留一个
  16 MiB 虚拟栈直至销毁；这不是常驻物理内存实测值。缓存格式、命中路径和回复校验不变。

Mac 主机回归（本目录执行，无设备）：

```sh
testdir=$(mktemp -d)
for t in completion compiler_worker; do
  xcrun --sdk macosx clang++ -fobjc-arc -fblocks -std=c++17 -Wall -Wextra -Werror -O2 \
    -Iobjc "tools/tests/test_${t}_host.mm" -framework Foundation -o "$testdir/$t" && "$testdir/$t" || exit 1
done
```

M4 对照基线 `c3f06a14`：抽取前后版本的线程交接、回调注册及完成方法，替代真实编译和 GPU
工作，模拟立即完成。-O2，先热身 100 次，ABBA 六轮，每版 12 个进程取批均值的中位数。
每进程 1,000 个空编译请求的交接从 16.287 降至 1.791 µs/次；30,000 个命令缓冲区
（每 64 次排空队列）无回调从 0.724 降至 0.377 µs/次，scheduled 和 completed 各一次从
0.835 降至 0.678 µs/次。这仅衡量主机前端开销，不是实际编译耗时、手机帧率或 iDroid 性能。

## iOS 27（24A446）：r2083 真机记录与后续修复

**真机 · 2026-12-14。** r93 进入桌面；r94 中 backboardd、SpringBoard 和
iconservicesagent 都拿到了 NativeV2 设备。启动后 56.349 秒结束的 2 秒窗口内，
`presents=240`、`submits=203`，分别统计软件呈现和显示提交。计数不能证明
屏幕无闪烁、黑帧或缺失图标。两轮记录均早于以下修复。

**Mac 回归 · 2026-12-15。** `23fdc37c` 清除渲染通道间残留的状态和绑定，
`561e3fed` 在顶点或片元缓冲显式解绑时令旧 FAU 模板失效。
从 [rust/](rust/) 运行以下命令通过 **258 项**、默认跳过 4 项。
这些用例不驱动手机 GPU，也未证明上述缺陷就是真机闪烁或黑屏的原因。

```sh
cargo test --offline --locked -q -p plj110nm-plan -p plj110nm-ffi
```

[主机 A/B 方法与结果](#host-coverage-and-performance-comparison)使用的是更早的两个版本，
不应把其中的 CPU 降幅归到这两次修复。下文的早期修订与阶段表只记录各阶段的状态。

## Earlier 24A446 performance and diagnostics

2079 enables fixed-index primitive restart on indexed triangle strips and
line strips. The r76 faulting submission contained 23 UInt16 triangle strip
draws with bit 19 off. The index contents were not captured, so that trace
alone cannot establish the cause of the MMU fault.

Since 2078 the driver leaves the diagnostic test queue, MSL test draws, shader success logs,
private-target blits, tiler readbacks and pre-draw instrumentation off by
default. Add the exact boot token `plj110_gpu_diag=1` to enable diagnostics at boot.
The explicit submission dump API, error reporting, fault snapshots and
56×56 timeout guard work independently. Compare real workloads with the same
settings. The display tick counter alone cannot establish delivered FPS.

2075 preserved RG16F tile format on discarded attachments. In r67 the
192×192 icon pass 37 returned 223/256 nonzero RGBA16F IOSurface samples,
up from 0/256 in r65. SpringBoard still crashed while initializing the
camera privacy indicator. Visible icon acceptance remains open.

On PLJ110 with iOS 27 build 24A446, r2063 reached the lock screen using NativeV2.
That run also exposed a fragment timeout in iconservicesagent. In both r48 and
r49 the vertex stream finished but the fragment stream stayed on scoreboard
slot 3. The driver retains GPU mappings when completion is uncertain.

In r2064 the Objective-C encoder checks for the affected 56×56 RGBA16Float
IOSurface pass in iconservicesagent. It checks the first four fragment
functions and framebuffer fetch masks, first primitive and vertex count,
load/store actions and ten draws. A match fails the command buffer before
submission through the normal error completion path. An affected icon may
be missing. Keep this workaround scoped until the fragment workload can
complete on the GPU. Earlier host-only qualification below is historical.

## Architecture

The [dedicated V2 factory](plugin/PLJ110NMV2PluginFactory.mm) used by the 2001+
line does not contain the legacy metal2vulkan/PanVK backend. Earlier mixed
bundles used a runtime selector. See the [backend overview](../README.md).

```
Apple Metal API (backboardd / SpringBoard / QuartzCore / apps)
   │
objc/PLJ110NativeMetalV2.mm     dynamic _MTLDevice subclass "PLJ110NMV2MetalDevice", queues, command buffers, events
objc/PLJ110NMV2Resources.mm     MTLBuffer / MTLTexture / MTLHeap / MTLResidencySet, IOSurface roots, memory pressure
objc/PLJ110NMV2Internal.h       private interfaces shared by the .mm files
objc/PLJ110NMV2Backend.mm       the only IOKit seam: PLJ110Render user client -> PLJ110NmBackendOps
   │  plj110nm_* C ABI v0 (objc/plj110nm.h)
rust/plj110nm-ffi               device, shared render group, CS ring, submission timeline, event holds,
                            resource layer (BOs, slabs, pool, heaps, purgeable, residency, IOSurface root/shadow)
rust/plj110nm-plan              CommandPlan arena + checked reader, fence/event tables, VA allocator, CSF encoder, emitter
rust/plj110nm-schema            generated #[repr(C)] bindings
schema/*.schema             the four contracts (single source of truth; tools/gen_schema.py)
   │
PLJ110Render (kernel: ABI v1 ops 0-14 unchanged; v2 ops in PLJ110RenderV2.inc, records generated into PLJ110RenderABIv2.h)
```

Reference design: UniXNU/NativeMetal `f884d7ea` (NativeMetal V2, not AdrenoMetal). Only
contracts and structure are carried over; no Adreno code (IR3, PM4, UBWC/GMEM, GOP) is used.

## Phase 1 snapshot (historical)

| Piece | State |
|---|---|
| Four contracts (`schema/`), C headers + Rust bindings generated | done; `gen_schema.py --verify`: 182 layout rows agree across JSON, cc `offsetof`, Rust `offset_of!` |
| `plj110nm_*` C ABI v0 (26 functions) | done; `check_ffi_header.py` keeps `objc/plj110nm.h` in step |
| Queues decoupled from CSG slots | done in user space: one render group per device, queues are planner FIFOs (kernel lease model is Phase 4) |
| Empty / sync-only command buffer -> real CSF submission (1 NOP word; kernel adds CALL/WAIT/SYNC_SET64) | done, mock-kernel tested |
| MTLEvent / MTLSharedEvent: wait-before-signal holds, per-queue commit order, CPU signal releases, listeners | done, mock-kernel tested; cross-process handles are P2 |
| Bounded fence wait (30 s, `NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS` clamped 1–120 s) | done |
| Device reconciliation (`docs/reconciliation/MTLDevice.tsv`) | see the current numbers from `tools/reconcile.py` |
| Encoders, resources, compiler, present | refused honestly (nil encoder / refused commit), counted in `plj110nmv2_status` |

## Phase 2 snapshot (historical)

| Piece | State |
|---|---|
| Buffers: `newBufferWithLength/Bytes/BytesNoCopy`, `didModifyRange:` (256 B atom CLEAN ranges at the next commit) | done; small buffers (≤ 8 KiB) share 256 KiB slabs, cache-atom isolated (kernel mapping table is 8192/client) |
| Deferred release: memory returns only after every commit naming it completed; a failed commit quarantines its resources | done, mock-kernel tested |
| Capped fence-gated BO pool (16 KiB–8 MiB classes, 8/class, 32 MiB, age trim) | done |
| MTLHeap: automatic + placement, `makeAliasable`, `usedSize`/`maxAvailableSizeWithAlignment:`, heap outlives its suballocations | done |
| Purgeable: Volatile resources discarded under memory pressure; leaving Empty re-backs fresh memory at the same GPU VA | done |
| Textures: Mali v14 layout (linear rows 64 B, slices 64 B; u-interleaved 16x16 tiles for Private), CPU `replaceRegion`/`getBytes` on linear storage, views, buffer-backed linear textures, memoryless | done (layout host-tested; CPU tiling deliberately avoided: CPU-visible storage stays linear) |
| IOSurface: one root import of the whole mapping per surface; shadow only for planes the GPU cannot address in place; `IOSurfaceGetSeed`-gated refresh, write-back after GPU writes | done, mock-kernel tested |
| YCbCr: native per-plane formats for 420v/420f/x420/xf20/422v/422f (R8+RG8, R16+RG16) | done |
| MTLResidencySet + queue attach (lifetime through every commit) | done (iOS 18 protocol attached at run time; iOS 16 clients never call it) |
| Cross-process MTLSharedEvent handles over IOSurfaceSharedEvent | done in the frontend; needs the kernel's `plj110_surf_events` path, otherwise honest nil |
| Kernel ABI v2: QUERY_CAPS2, IMPORT_IOSURFACE_ROOT (caller's own mapping only), RESIDENCY_COMMIT (handle validation), FENCE_TIMELINE query | done; `plj110/tools/tests/plj110_render_v2_host.cpp` runs the real include against stubs. SUBMIT_PLAN (P4) and ALLOC_SCANOUT (P5) still answer Unsupported |

## Checks

```
tools/run_host_checks.sh     # gen_schema --verify, check_ffi_header, reconcile --check, cargo test -D warnings, kernel v2 host fixture
```

The ObjC++ files need the iOS SDK (Mac build through `plj110/build/scripts/build-general-metal.py`,
which also runs the schema/header checks). The 2078 arm64e build passed these checks.

### Host coverage and performance comparison

From `plj110/metal/NativeV2/rust`:

```sh
cargo test --offline --locked -p plj110nm-ffi recorded_damage
cargo test --offline --release --locked -p plj110nm-ffi perf_ffi_baseline -- --ignored --nocapture
```

The recorded-ABI regression submits pairs of frames before waiting. It checks
the **submitted** fragment bounds after switching portrait, landscape and
odd-sized targets. A clipped one-pixel corner, boundary-crossing draw, CLEAR
or subsequent unscissored LOAD fails; a conservative full-frame pass is valid.
A mock completion is not evidence that pixels reached a display.

For an A/B, use the same `perf_bench.rs` on both revisions. Run five ABBA
cycles with fresh release test processes and take the median of each process's
P50 or P95 (20 warmups and 200 samples per case per process). One arm64 Mac
run with Rust 1.99.1, A = `7193ab3b`, B = `d9e91664`, measured the following
record + mock commit costs. Timings are observations, not pass/fail thresholds.

| Case | CPU P50 in µs, A → B | Command stream observation, A → B |
| --- | --- | --- |
| 120 scissored layers | 65.4 → 38.4 | VT words 4311 → 1152 |
| Partial LOAD | 7.55 → 5.6 | Bounding-box pixels 3461040 → 32768 |
| 200 indexed draws | 27.3 → 25.4 | VT words 1539 → 740 |
| Multiple passes | 9.65 → 8.2 | Flushes 28 → 19, waits 68 → 59 |
| Empty LOAD | 1.7 → 1.4 | 28 words on both builds |

`bbox_tiles` counts 16×16 grid cells intersecting the emitted bounds, not
hardware tile jobs. The partial LOAD's 13667 → 128 cells do **not** establish
a 107× speedup, a DRAM transfer count or a power reduction. Device frame
delivery, visual correctness and energy still require separate measurement.

## Historical Phase 1 assumptions

- A new-line draw needs Phase 3 (AIR->NIR->Mali) and Phase 4 (encoders). Until then the
  64x64 triangle probe can only pass on the legacy line; Phase 1's device acceptance is the
  self-test (`PLJ110 NMV2: selftest PASS`).
- iOS 16.7's Metal.framework predates `MTLResidencySet` and the MTL4 protocols (iOS 18+). The
  ResidencySet object will exist for the contract, but no iOS 16 client calls it.
  The `ios16` column of the reconciliation table stays `unverified` until it is filled from the iOS 16.7 SDK / dyld cache.
- The bundle can carry only one Rust runtime, so `plj110nm-ffi` is linked as an rlib into the existing
  bridge staticlib (`extern crate plj110nm_ffi` in `../General/bridge/NativeMetalBridge.rs`). Phase 6
  removes metal2vulkan/PanVK, and plj110nm-ffi then becomes the staticlib itself.
- NativeMetal's `cpp/air-to-nir` is MIT, and everything except `ir3_pipeline.cpp` is a Mesa-NIR front end
  (bitcode reader, AIR metadata, AIR->NIR). It is the starting point for Phase 3, with the Panfrost/Bifrost
  backend in place of IR3.

## Revision numbering

New-line plugin revisions use their own range starting at **2001** (legacy line: ≤ 1999).
For 24A446, build the compiler with `ARCH=arm64e BUILD_DIR=build-ios-arm64e`
and the matching arm64e Mesa libraries. With the Xcode developer directory selected,
set `SDKROOT=$(xcrun --sdk macosx --show-sdk-path)` in the environment and run
`python3.13 -I plj110/build/build.py plugins --revision N --plugin-arch arm64e --name NAME`
from the repository root. This path needs rust-src for Rust 1.98.0 and llvm-objcopy.
It adapts Rust indirect calls and callbacks for arm64e before signing. The default
arm64 build remains for iOS 16. Each new package requires a kernel with its matching
allowlist and a separately authorized mailbox update (`./plj110 mailbox` runs this build and updates the
tracked allowlist for iOS 27).

### Command history and IOSurface pitch

Finished CPU command streams can move into the bounded diagnostic history
rather than being cloned for each queue. This does not remove the GPU ring
upload copy. 32-byte IOSurface pitches use the existing aligned shadow and
copy-back path when needed; linear texture-buffer limits and hardware
coherence rules are unchanged.
