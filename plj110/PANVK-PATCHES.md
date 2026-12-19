# PanVK / metal2vulkan 补丁与诊断令牌参考

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **范围**：本文记录 General Metal 旧线（插件修订号最高 1999，经 metal2vulkan + PanVK）的补丁和 boot-arg 令牌。iOS 27 当前使用的 NativeMetal V2（修订号 2001 起，当前 2103）不含 PanVK 和 metal2vulkan，见 [`metal/README.md`](metal/README.md)。下文的本地输入表、构建说明和验证记录是 2026-11 的 iOS 16 状态；当前固定输入见 [`../NOTES.md`](../NOTES.md) §2.2/§2.3。

## UniXNU Metal2Vulkan 热路径移植

PLJ110 继续使用 `963f0e64` 和原有 Mali/PanVK 补丁。在 `0100-local-changes.patch` 后应用：

- `0101`，移植 `d4a111c35`。Compute dispatch 从 command buffer 借用 device，省掉临时引用计数操作。当前命令和 encoder 都没有 shadow 时跳过 shadow 规划，空 copy 列表直接返回。已有 shadow、别名判定和资源保留仍走原路径。
- `0102`，移植 `32fe7f9fd`。第一次创建指定大小的只读零缓冲区时持有 neutral 缓存锁，并发请求共享同一缓冲区。保留上游的并发回归。
- `0103`，合入 `31b0f28ee` 和 `b707496d7`。Render encoder 优先查找上次命中的 heap part，先比较 plan，命中时复用原槽位，满时替换最久未用的一项。
- `0104` 更新 PLJ110 shadow 类型、DeviceOptions 和 Darwin QoS 的主机测试夹具，使现有测试能在当前补丁栈上编译。

参考 fork 为 [UniXNU Metal2Vulkan `87a869f7`](https://github.com/UniXNU/Metal2Vulkan/tree/87a869f7fc4b73265d4812c40d8cccb6a83c7b17)。`963f0e64` 到该版本有 7,692 个提交；新版本的 native presentation、host import 和 shader tail floor 依赖新版接口，PLJ110 仍使用当前已接入的提交和内存路径。

补丁变化会改变源码 stamp。为插件构建准备新的 source 目录并显式传入，保留旧快照：

```sh
runtime=plj110/out/metal2vulkan-963f-unixnu-source
python3 -I plj110/build/scripts/prepare-metal2vulkan-963f.py --dest "$runtime"
python3 -I plj110/build/build.py plugins --revision "$revision" --runtime-source "$runtime" --name "$name"
```

使用新的插件 revision 和候选名。插件打包会更新 kernel allowlist，需要与同版 mailbox 包配套。

## GPU277: portable upstream cache fixes and vertex padding (2026-11-11)

Runtime stays pinned to metal2vulkan `963f0e64`; the original ce63701 series,
`adrenometal-20be9f9/SERIES` (0031–0034), then `0100-local-changes.patch`
are applied in that order. The build stamp includes every patch. Re-prepare to
a **new** runtime directory when the stamp changes; do not overwrite the old
276 source/bundles. A pristine checkout is identified by its commit, not
`stage_trace.rs` (that file is itself introduced by the patches).

From AdrenoMetal `20be9f966a0b947238f80dec22a91bf6c9dfc0a0`: memory-kind
accounting, stop retrying cache atime updates after EPERM/EACCES, age parked
buffers/images and kept empty blocks even when no further allocation happens,
and protect the room thread's Vulkan calls with the exit guard. The frontend
also adapts `46fdc91`'s process-lifetime memory-pressure dispatch source; its
callback releases idle runtime blocks and our index cache, not live resources.

Padding defaults to an immutable UInt32 index stream `0..count-1` followed by
copies of `count-1`, with `baseVertex=vertexStart`, unchanged vertex bindings
and instances. This preserves `vertex_id` / `base_vertex`, including procedural
positions, without a CPU snapshot of GPU-produced or late-written vertices.
Cache: at most 32 streams / 1 MiB, each held by its pending command buffers;
64 extra allocated tail bytes also leave room for existing PanVK IB widening.
Only complete triangle lists up to 65536 vertices, signed-safe base/range,
rasterization enabled, fill mode and compiled vertex stages **without**
memory writes/atomics qualify. Application indexed/indirect draws are unchanged.
Tokens: default = indices; `plj110p1` = legacy snapshot; `plj110p0` = no padding
(takes precedence). Logs: `PLJ110 PAD: mode=2`, `indexed=`, hits/misses/coverage.
The old hardware replay proved snapshot padding, **not this new index path**;
pixel correctness and performance still require a matched on-device scene.

`plj110lc` only links an import of the entire IOSurface mapping, and publishes the
whole-surface clean seed only after complete cache-span coverage. Subrange or
plane imports retain ordinary explicit maintenance. A failed CPU-acquire
mapping no longer consumes the GPU-dirty flag. No coherent-memory assumption,
InPlaceWrites, cache deletion, new page size or new hardware cache bypass.

Also reviewed UniXNU-sheng `c73f9c0` and Adreno740 `a7c83cf`: their low DRAM
bank adoption, A740 pool/CP/ring switching, synchronized context BO exclusion,
and Turnip `gmem,nocb` policy are not Mali CSF/PanVK implementations. Do not
port their MMIO, 4 KiB assumptions, or macOS framebuffer/flush changes. PLJ110
already keeps never-exposed private BOs and WC pages out of redundant cache
passes; cached IOSurfaces are not equivalent to those synchronized BOs.


> 从 BUILD.md 拆出(原「Local migration status」)。记录构建时打的补丁和 boot-arg A/B 令牌;补丁文件在 `plj110/build/third_party/`。
> 提到的 pan2xx 验证产物是迁移当时(2026-11-01)的,已过时。`prepare-local.py` 现在检查 `.local/apple/ios16-20H392`，不再引用下表的 `.local/heliodarwin/...` 路径。


The build Mac now keeps required inputs inside this repository's gitignored
`.local/` directory. `local.json` and `config.example.json` resolve relative
`dxb` and `root_manifest` paths against the repository root.

| Local input | Purpose |
| --- | --- |
| `.local/dxb/` | Frozen XNU objects, export headers, source headers and fakeroot |
| `.local/plj110/plj110/out/pan220-batched-cache-ranges/` | Private root extent manifest and retained candidate inputs |
| `.local/plj110/work/plj110-metal-render/` | Mesa/AIR frontend, latest pan205 runtime source used by pan207, libdrm and host build tools |
| `.local/heliodarwin/work/ios16-20H392/` | Apple input for root construction (never commit) |
| `.local/plj110/work/plj110-metal-install-pan172/edited-root.hfs` | Single retained historical installation root; NOT a current device backup |

`python3 plj110/build/prepare-local.py --check` verifies the required layout.
Without `--check` it connects the local workspace to maintained scripts and
`plj110/metal/General` with relative symlinks, preserving replaced entries.
Inputs must already exist; cloning git alone does not supply private data or
third-party build trees. `requirements-metal.txt` records the migrated venv
versions; `local-source-lock.json` records the source snapshot hashes before
the maintained build-time patches described below.
The migrated Mesa configuration text and venv entrypoints were rebased to the
new workspace. For another checkout location regenerate build configurations
and the venv; copying Meson caches is not a portable installation method.

User-space plugins are built through `build.py` (see "Metal/PanVK plugins"
below); the individual entrypoints in `build/scripts/` remain callable.

Metal defaults to pinned 963f0e64 plus the tracked patch series and enables the latest runtime
bridge macros; pan205 below is historical. `--runtime-source` and `--source-library` options from the old
workspace are preserved. Rust's old `general-target` cache was discarded;
its next build will regenerate it. Mesa/AIR and PanVK source trees serve
different purposes and must not be collapsed into one “newest Mesa” tree.
The patch snapshots below preserve historical provenance (including original
paths); applying them to fresh dependencies still requires path substitution.

The Metal build applies `0023-quality-of-service-on-ios.patch` before compiling
the runtime, and accepts an already-patched source snapshot. It enables Apple's
QoS requests on iOS for submission, completion and compiler threads. The patch
comes from [AdrenoMetal at 831a9dc](https://github.com/UniXNU/AdrenoMetal/blob/831a9dcbd6ac7de89a11bdaf031e07b9aadfa3c8/bridge/patches/0023-quality-of-service-on-ios.patch).

The native PanVK builds also apply `02-panvk-host-linear-images.patch` to the
retained PLJ110 integration. It enables modifier image layouts and accepts only
the linear modifier for host-pointer imports; fd sharing stays disabled.
The Metal build applies `0025-host-pointer-linear-textures.patch`, which
negotiates the modifier extension independently of dma-buf support. The PLJ110
bridge defaults to the `InPlace` shadow-write policy; `plj110h1` explicitly selects
`InPlaceWrites` (known swipe-mosaic risk). Format, usage, explicit pitch, memory type, alignment
and allocation bounds are checked before binding; unsupported textures keep
their shadow path. `PLJ110 TEXTURE routes` logs direct imports, explicit-pitch
images and fallback counters at the existing sampled surface-log cadence.

`03-kraid-hsr-metadata.patch` fills Kraid's previously empty fragment HSR
metadata from its final scheduled instructions, following the retained BIR
`va_gather_hsr_info.c` contract. Tile reads, centroid/coverage reads and work
before ATEST/ZS_EMIT feed the existing DCD eligibility decisions. This neither
enables the HSR prepass nor disables HSR globally. The first four tile-reading
DCD decisions log `PLJ110 HSR tile-read`; hardware flicker repair is not yet proven.

`04-panvk-hsr-cull-all-rts.patch` (applied after 03) closes a gap between
upstream v13+ `hsr_can_cull` and the legacy FPK rule: FPK refuses to kill
earlier fragments unless the draw writes every bound colour RT
(`!(rt_mask & ~rt_written)`), HSR did not. CoreAnimation keeps a memoryless
colour1 scratch across draws and reads it back with LD_TILE, so an RT0-only
opaque draw could cull an earlier draw's colour1 writes. With the patch a
draw may cull only if it really writes every bound RT (write-disabled or
zero-mask RTs count as unwritten). It only removes culling. Policy is chosen
once per process from an exact boot-arg token, so one plugin build supports
an A/B without a mailbox update: none = fixed rule, `plj110h2` = unmodified
upstream, `plj110h0` = HSR cull and be-culled both off. Logs: `PLJ110 HSR policy`,
up to 48 distinct `PLJ110 HSR DCD` signatures per process and `PLJ110 HSR totals`
at power-of-two draw counts (>=256) and every 65536 draws. Variant boot
images: `build.py boot --kernel <out>/kernel.development.plj110 --name <n>
--boot-arg plj110h0` (the normal 602-byte args leave room for one 4-byte token).

`05-panvk-index-fetch-audit.patch` (after 04) only logs: every vkCmdDrawIndexed
whose (firstIndex+indexCount)*indexSize exceeds the bound INDEX_BUFFER_SIZE
(`PLJ110 PANVK IDX OOB`, first 32 then powers of two), up to 16 distinct
topology/index-size/restart/instancing kinds (`PLJ110 PANVK IDX KIND`) and totals
every 65536 indexed draws. No state change.

`plj110vf` (exact boot-arg token, frontend) captures whole backboardd command
buffers: at uptime 60/80/100 s (or `plj110_metal_geometry_start=` + k*20 s, k=0..2) the
next three command buffers, at most 160 draws each. Per draw: shaders, blend
and write masks, pass attachments, viewport/scissor, raster, index buffer
identity/offset/length, effective vertex ids (up to 96), decoded attribute 0/1
of every referenced vertex (up to 64) and the first 16 floats of vertex slots
2/3 (`PLJ110 FRAME DRAW/STATE/VBUF/IDX/I/V/U`). The vertex and index byte ranges
each draw fetches are snapshotted at encode and copied again by a GPU blit
appended at commit; after completion `PLJ110 FRAME GPU CHECK` reports differing
bytes (GPU copy vs encode snapshot) and CPU bytes changed since encode, with up
to 24 `PLJ110 FRAME GPU DIFF` rows. The blit is extra work after the original
passes; original draws/state are unchanged. These are uptime windows, not app
transition triggers. The GPU277 full input (2026-11, iOS 16) was 603 bytes:
appending a space and `plj110vf` would be 608, past the 607-byte bound. Preserve the
complete hardware/root arguments and plan equivalent compaction before a capture
build; the old 602-byte examples did not match that input.

`plj110tile=1` only observes texture creation and explicit CPU/blit uploads for a
width **or height** of 250..270, plus samplers (600 lines per process). It does
not observe render/compute writes, views or draw geometry; no upload record
does not exclude GPU-generated tiles or atlas subrects. `PLJ110RenderPixelCapture`
preserves small images up to 128x128, but emits only a 32x32 grid for larger
ones. Its full-image hash is not a full-image pixel dump: neither the grid nor
the hash can locate a narrow seam. A transition capture needs native-resolution
rows/strips and matching source/output/geometry identities before attributing
screen-space spacing to a texture layout or cache boundary.

`06-panvk-widen-index-range.patch` (common panvk_vX_cmd_draw.c): when an index
buffer is bound with an explicit size (metal2vulkan's maintenance5 path binds
exactly count*indexSize), the bound range is widened to the end of the
VkBuffer, never past it. 219 showed the last triangle of such draws lost or
pulled to vertex 0 while GPU-visible index/vertex bytes were correct. Exact
token `plj110i0` keeps the requested size for A/B. Logs `PLJ110 PANVK IB policy` and
up to 8 `PLJ110 PANVK IB WIDEN` lines per process.

`07-panvk-fpk-write-masks.patch` (after 04/05): upstream
`allow_forward_pixel_to_kill` requires `!(rt_mask & ~rt_written)`, but
`rt_written` is the shader's outputs and ignores colour write masks.
CoreAnimation's mask/clear draws output both RTs with colour0 write mask 0,
so they were allowed to kill earlier, still-unshaded colour0 fragments they
never overwrite. With the patch the rule uses the RTs really written
(write-disabled or zero-mask RTs excluded). Token `plj110f0` keeps upstream FPK.
Logs `PLJ110 FPK policy`, up to 32 `PLJ110 FPK DCD` signatures and `PLJ110 FPK totals`.

`08-panvk-serialize-passes.patch` (after 07) is a diagnostic switch, off by
default: exact token `plj110s1` makes each render pass's vertex/tiler work wait
for all earlier fragment work of the queue, so render passes never overlap.
`PLJ110 PASS SERIALIZE` logs the mode per process. Separately, the PLJ110 queue bridge
accepts `plj110tb` to link 16 tiler-heap chunks (32 MiB) instead of 5 (10 MiB);
`PLJ110 TILER HEAP` logs requested/linked chunks.

`09-panvk-v14-cull-zero-area.patch` (after 08): upstream sets the DCD
`Cull Zero Area` bit only below v14, although the v14 DCD still has it.
CoreAnimation's Control Center platter draws are triangle lists whose first
two triangles are zero-area; on v14 their last real triangle was missing.
The patch sets the bit on v14 (default); token `plj110z0` keeps upstream.
`PLJ110 CULL ZERO AREA` logs the mode per process.

`10-pan-compiler-bir-ab.patch` (src/panfrost/compiler/pan_compiler.c) is a
compiler A/B: exact token `plj110bf` compiles external fragment shaders with BIR
instead of Kraid, `plj110bv` vertex shaders, `plj110ba` both; internal and compute
shaders stay on Kraid; default unchanged. The compiler-flags cache key follows
the override. Logs `MESA: info: PLJ110 compiler A/B mode=`.

Detailed Metal blur/graph/pixel capture is now opt-in, not normal rendering
work. Default builds do not copy diagnostic setBytes data, retain diagnostic
resource tables, format per-pass graphs, add readback encoders or dump pixels.
`plj110_metal_capture=1` in the boot arguments enables bounded CPU input/graph
capture; `plj110_metal_pixels=1` also enables the intrusive GPU pixel readbacks.
The existing surface-route and aggregate render/display counters remain on.

Vertex/triangle-only investigation uses `plj110_metal_geometry=1` (exact short
alias `plj110vg` when the607-byte boot-arg payload is full), independently
of the old input/graph/pixel flags. It captures CPU inputs in three 30-second
uptime windows starting at45s (`plj110_metal_geometry_start=<0..3600>` overrides
the start). Each window reserves two draws each for multi-quad blur, ordinary
blur and non-blur composition, at most18 draws/process. Up to96 effective
indices, every uniquely referenced shared-CPU vertex record (up to64 bytes),
vertex layouts/bindings, matrix/UV inputs, explicit/default viewport/scissor,
raster state and CB commit/completion identities are recorded. Counts beyond
the cap, unavailable/private data, instance stepping, OOB records and
truncated records are explicitly marked; these are not validated full draws.
Inline-byte offset records follow the active runtime's zeroing behavior.
This adds no GPU commands, barriers, readback or shader substitution, but CPU
logging/retention still perturbs timing. It is not a measured GPU-output or
FPS fix. Keep the normal `boot.json` unchanged: pass a separate packaging
JSON through `build.py --boot-config <path>` for this diagnostic candidate.

Validation: full kernel compile/link/boot packaging succeeded at
`plj110/out/migration-check/boot.img` (9,416,704 bytes). PanVK rebuilt successfully
(836 Ninja steps) and a temporary revision 9999 bundle packaged/signed.
Logs are in `plj110/out/migration-check/` (a one-off 2026-11-01 output; `plj110/out` was
cleaned on 2026-12-15, so it is not guaranteed to exist). No device operations
were run, no allowlist changed, and the complete Metal Rust rebuild was not run
after cache deletion. These artifacts are not hardware-verified.

Historical diagnostic/recovery/install scripts (formerly `plj110/legacy/`) were
removed on 2026-11-03; recover them with `git show ca5b8d5:plj110/legacy/<path>` and
read `plj110/legacy/README.md` there before using any of them. The original generated
`check-root.sh` is absent from the supplied workspace. Mailbox updates now
require an explicit `--root-check` script; the check is never bypassed.

## 14-panvk-bo-pool-trim (2026-11-29)

PanVK command pools keep the BOs a command buffer releases on free lists
(cs, desc, varying, tls, tls_big) for reuse. Nothing ever returns them:
`vkTrimCommandPool` is not implemented, the reset-release flag only drops
`tls_big`, and metal2vulkan never destroys its pools.

Boot 490 (`PLJ110 RENDER LIVE-SHAPE`) recorded backboardd holding 3,309
CPU-mapped 16–64 KiB BOs, 1,934 of them older than 30 s. They filled the
per-client 4,096-entry native map table. A 16 KiB private allocation was
then refused at that ceiling, and the device was lost.

`panvk_pool_reset` now keeps at most 32 free BOs per list. The surplus is
unreferenced, which unmaps it and frees it to the kernel. This is the same
path pools without a BO pool already take on every reset.

Both `build-panvk-incremental.py` and `build-panvk-native-ios.py` apply the
patch; the latter also gained the missing `13-panvk-pad-guard`.
