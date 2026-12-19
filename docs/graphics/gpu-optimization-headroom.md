# GPU Optimization Headroom — PLJ110 (MT6993 / Arm Avalon) vs UniXNU Adreno740 playbook

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

Read-only evaluation. No production code was changed by this report.

Inputs:
1. https://unixnu.com/zh/porting/gpu — "GPU 与 Metal 适配" (Adreno740 / SM8550 port). Its
   optimization rules are quoted below as (a)…(g).
2. Our stack: `plj110/kernel/src/iokit/Kernel/arm/` (abbrev **K**), `plj110/metal/General/` (**M**).
3. The vendor Android GPU driver for the *same silicon*:
   `/Users/tosasitill/HelioDarwin/oppo-source/modules/vendor/mediatek/kernel_modules/gpu/`
   (**V**). MT6993 builds `gpu_mali/mali_avalon/a16w` = Arm DDK **r54p1-11eac0**, CSF front-end
   (`V/a16w/config/cflags.bzl:77`, `V/a16w/config/fragment/mt6993.fragment:5`
   `CONFIG_MALI_CSF_SUPPORT=y`, `:6,11` real HW + large pages). Ideas only — that tree is the
   Android side and is not linkable into XNU.

Verification level of every claim is labelled: **DEVICE** = from a log the device produced,
**CODE** = read from the working tree, **VENDOR** = read from the Android driver, **INFER** = my
reasoning.

## 1. Measured envelope (what we are optimizing against)

**DEVICE**, rev231 log, 1,332 jobs / 31 windows (`rev231-submission-performance.md` §2, removed 2026-12-15; see git history):

| kernel phase | mean µs | share | what it contains (CODE) |
|---|---|---|---|
| owner | 1.5 | 0.0% | render-owner lock |
| pre_cache | 3,021 | 25.0% | CPU cache maintenance before GPU |
| storage | 338 | 2.8% | stream setup, publish, 64 KiB ring clean, 64 GPU cache cmds/stream |
| start | 536 | 4.4% | `flush_gpu()` + `install_as()` + group start |
| wait | 6,156 | 51.2% | completion-fence poll loop |
| retire | 354 | 2.9% | group halt + `flush_gpu()` + `remove_as()` |
| post_cache | 1,605 | 13.3% | cache maintenance after GPU |
| **sum** | **12,011** | | |

- **DEVICE** 9 frames/s at 23% GPU utilisation, ~10 ms/job ([K/plj110_gpu_dependencies.c:220](/Users/tosasitill/ios_plj110/plj110/kernel/src/bsd/dev/plj110_gpu_dependencies.c#L220)).
  INFER: we are overhead-bound, not shader-bound.
- **DEVICE** 59.2 MB pre + 33.5 MB post cache-maintenance bytes per job; 74,496 cache-range calls,
  54,681 B average range vs 62,937 B average BO; WC skipping saves ~362 MB/job; rev246 measured
  ~82 MB cleaned + ~47 MB invalidated per job across all imports.
- **DEVICE** frontend `ctc` (commit→callback) p50 15,602 µs, p95 27,621 µs, p99 43,629 µs,
  max 47,101 µs; `T queue` p95 ≤32,767 µs, max 48 ms; in-flight `Q max=2`
  (`rev231-runtime-audit.md`, `rev231-metal-latency.md`, both removed 2026-12-15; see git history).
- **DEVICE** table ceilings: 1,024-entry mapping table full at 65 s (~900 BOs)
  ([K/PLJ110RenderKernel.h:8-13](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderKernel.h#L8));
  512 MiB budget reached in <1 min with no recovery
  ([K/PLJ110RenderService.cpp:126-128](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L126)).
- **NOT MEASURED**: there is no FPS/stutter metric, no GPU-timestamp→stage join, no dropped-event
  count anywhere in `docs/graphics`. `first-frame-experiment-plan.md` (removed 2026-12-15; see git history) was design-only, every entry
  still `predicted`.

## 2. Rule-by-rule against the UniXNU playbook

| # | UniXNU rule (Adreno740) | PLJ110 today | Verdict |
|---|---|---|---|
| a | BOs = pageable **write-combined** descriptors; page attributes set once per batch, restored on free | WC is the default (`kIOMapWriteCombineCache`, [K/PLJ110RenderService.cpp:139-143](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L139), `:226-230`) ✔. But every fresh WC BO is scrubbed with `dc civac` over its **whole** length at alloc ([K/PLJ110RenderService.cpp:28-42](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L28), call `:254`), attributes are never restored on free (`PLJ110RenderRelease` `:302-312`), and a per-page re-assert walk exists off-by-default (`plj110_wc_check`, [K/PLJ110RenderMemory.cpp:14-37](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderMemory.cpp#L14)) | **partly met**; residual cost is alloc-time scrub + no reuse |
| b | own memory mapped with a **batch exclusive** SMMU call (no alias check); imports batch-mapped per cache category | No SMMU at all — GPU MMU translates with SMMU in bypass ([K/PLJ110CSF.cpp:234-236](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110CSF.cpp#L234)). PanVK accepts **IMMEDIATE only**, one `PLJ110RenderMap` IOKit round-trip per op, 4 KiB pages only ([M/panvk/PLJ110PanVKMemory.c:206-207](/Users/tosasitill/ios_plj110/plj110/metal/General/panvk/PLJ110PanVKMemory.c#L206), `:274-286`) | **not applicable as written**; the equivalent need (batched, alias-check-free binding) is unmet |
| c | unmap: 1 TLBI per page ≤512 pages, ASID-wide above | No per-page or per-ASID TLBI anywhere. The only invalidation is whole-AS `AS+0x18 UPDATE` bracketed by `idle_as()` polls ([K/PLJ110CSF.cpp:237-246](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110CSF.cpp#L237), `:350-377`) | **absent**, replaced by something far coarser |
| d | **no TLBI on the submit path**; mapping fills invalid leaves only; unmap invalidates its own pages; upper levels untouched | Leaf-fill-is-invalid-only ✔ ([K/PLJ110RenderPageTable.cpp:93-104](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderPageTable.cpp#L93)); but `prune()` rewrites upper-level entries (`:50-64`, `:113-114`), and submit does `flush_gpu()`+`install_as()` … `flush_gpu()`+`remove_as()` — 2 full L2+LSC flushes and 4 AS-idle waits **per job** ([K/PLJ110RenderEngine.inc:400](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L400), `:460`) | **violated**; this is the structural difference |
| e | object lookup = handle-indexed, bounded by memory | Handles are monotonic but lookup is a linear scan; 5 unconditional `for(auto &r:c->resources)` O(4096) walks per submit ([K/PLJ110RenderService.cpp:167-183](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L167); [K/PLJ110RenderEngine.inc:339](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L339), `:465`; [K/PLJ110RenderCachePlan.inc:63](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderCachePlan.inc#L63)), plus O(count≤1152) PA scan **per level per leaf** ([K/PLJ110RenderPageTable.cpp:39](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderPageTable.cpp#L39)) | **absent** |
| f | 2 rings by priority; FIFO across priority; preemption saves tile memory; **interactive QoS** on scheduler + completion threads | 1 immutable 16 KiB ring per stream, 3 streams/group, ≤8 groups; `priority` is validated 0..1 and only written into the CSG request word; no QoS/priority call exists in these files; submit is synchronous submit-**and**-wait under one global lock ([K/PLJ110RenderEngine.inc:25-29](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L25), `:425-451`; [M/panvk/PLJ110PanVKMemory.c:165-184](/Users/tosasitill/ios_plj110/plj110/metal/General/panvk/PLJ110PanVKMemory.c#L165) `wait_bo` waits for the last submission of the whole connection) | **absent** |
| g | idle own-image backing pooled as **spares**, aging at 10 s, reclaimed on failure/pressure; spare before new block | No client-BO pool anywhere. `PLJ110RenderRelease` frees immediately ([K/PLJ110RenderService.cpp:302-312](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L302)); PanVK `bo_free` frees immediately ([M/panvk/PLJ110PanVKMemory.c:80-89](/Users/tosasitill/ios_plj110/plj110/metal/General/panvk/PLJ110PanVKMemory.c#L80)); `PLJ110BufferManager` is metadata-only by design ([M/PLJ110BufferManager.h:2-5](/Users/tosasitill/ios_plj110/plj110/metal/General/PLJ110BufferManager.h#L2)); desktop pool is fixed 2 buffers, disabled after 3 presented / 8 attempts / one >100 ms ([K/PLJ110DesktopWorker.inc:26-31](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110DesktopWorker.inc#L26), `:122-128`) | **absent** |
| 4 | pipeline cache **pre-warm**: `__DATA,__primelist` of every `.metallib`, background thread 90 s after device open, busy=8 CBufs/250 ms, resumable `prime-*` progress, build-id = runtime build + driver `LC_UUID`, optional pipeline pack | No priming of any kind. `MTLCompilerService`-side compile is **synchronous and joined by the caller** ([M/NativeMetalCompiler.inc:6-18](/Users/tosasitill/ios_plj110/plj110/metal/General/NativeMetalCompiler.inc#L6)); persistent caches do exist (shader cache keyed on LC_UUID+request bytes, `:19-45`,`:130-137`; Vulkan cache at `/private/var/mobile/Library/Caches/PLJ110GeneralMetal`, [M/PLJ110GeneralMetalFactory.mm:38](/Users/tosasitill/ios_plj110/plj110/metal/General/PLJ110GeneralMetalFactory.mm#L38)) but only *after* first use; `VkPipeline` is created at draw time ([M/NativeBridgeMetalFrontend.mm:2225-2235](/Users/tosasitill/ios_plj110/plj110/metal/General/NativeBridgeMetalFrontend.mm#L2225)) | **absent** — biggest qualitative gap for stutter/first frame |
| e′ | 8-bit BGRA fb: sysmem+nocb default, **lazy transient attachments kept in tile memory**, memoryless stays in tile, MSAA forced to 1× | BGRA8 ✔, but tile shaders are refused outright (`supportsTileShaders`=no, `tileWidth/Height`=0, [M/NativeBridgeMetalFrontend.mm:942-949](/Users/tosasitill/ios_plj110/plj110/metal/General/NativeBridgeMetalFrontend.mm#L942)) while `supportsMemorylessRenderTargets=1` is advertised ([M/bridge/NativeMetalObjects.rs:472-473](/Users/tosasitill/ios_plj110/plj110/metal/General/bridge/NativeMetalObjects.rs#L472)); `VK_IMAGE_CREATE_TRANSIENT`/`MEMORY_LAZY` never appear in `M/panvk`; captured drawable-sized passes are `load1/store1` (43 in rev212) and `DontCare` still stores ([first-frame-rendering-audit.md](/Users/tosasitill/ios_plj110/docs/graphics/first-frame-rendering-audit.md) §2.1, [control-center-vs-folder-rendering.md](/Users/tosasitill/ios_plj110/docs/graphics/control-center-vs-folder-rendering.md) §2.1-2.2); MSAA not forced | **absent** |
| f′ | frame diagnostics: 8 named stages, CPU uptime + calibrated GPU timestamps, per-interaction A/B, static-desktop and lockscreen rows separate | Stages exist as bucketed logs (age/queue/submit/ctc/inflight/cache/WSI, [M/NativeBridgeMetalFrontend.mm:143-163](/Users/tosasitill/ios_plj110/plj110/metal/General/NativeBridgeMetalFrontend.mm#L143)) and 8 kernel phase means, but GPU counter sets are **not joined** to the stage chain ([M/NativeMetalCounters.inc:1-50](/Users/tosasitill/ios_plj110/plj110/metal/General/NativeMetalCounters.inc#L1)) and no interaction-keyed comparison exists | **partial**; the missing half is what the other six rules would need as a gate |

## 3. What the vendor driver for the same GPU does (copyable, cited)

1. **Never invalidates on submit.** Invalidation is per-AS, **VA-ranged**, and happens on
   map/unmap/fault paths only: `AS_COMMAND_FLUSH_PT|FLUSH_MEM` + `mmu_hw_do_lock_no_wait` +
   `wait_ready` (**V**/mmu/mali_kbase_mmu_hw_direct.c:543-608), with `op_param.flush_skip_levels`
   skipping untouched PGD levels (`mmu/mali_kbase_mmu.c:1919`) and, for `arch_major>11` (Avalon),
   **TLB-invalidate-only** instead of a full L2+LSC flush (`mali_kbase_mmu.c:357-360`,
   `1935-1938`). This is the hardware-supported answer to playbook rule (d) on *our* GPU.
2. **Hardware coherency instead of software maintenance.** Coherency comes from the DT
   (`of_dma_is_coherent()` → `COHERENCY_ACE_LITE`, **V**/mali_kbase_core_linux.c:4818-4859);
   MT6993 uniquely enables `CONFIG_MALI_MTK_COHERENT_DMA_BUF=y` (**V**/config/fragment/mt6993.fragment:101)
   and attaches coherent dma-bufs to a separate `mali_dma_coherent` device
   (`mali_kbase_mem_linux.c:1617-1708`). CPU-side maintenance is only `dma_sync_*` for page tables
   when non-coherent (`mali_kbase_cache_policy.c:53-64`); pool pages are synced **once at
   allocation** (`mali_kbase_mem_pool.c:222,298,674`). INFER: the ~93 MB/job of CIVAC/IVAC we pay
   is what the vendor does not pay on this SoC.
3. **Pools with an RT refill thread.** 4 KiB + 2 MiB pools per context/device, 64 MiB caps
   (`mali_kbase_mem.h:992-1006`), plus MTK **mGMM**: rank-aware pools, `RANK_POOL_LIMIT=256MB`,
   `REFILL_TARGET=32MB`, `PREFILL_TARGET=64MB`, boot prefill, and a `SCHED_FIFO` prio-2
   `mgm_refill_worker` that speculatively allocates/splits order-10 blocks
   (**V**/../base/arm/memory_group_manager/memory_group_manager.c:43-46, 666-738, 964-995, 1450-1478).
   Reclaim is shrinker-driven above the refill target only.
4. **2 MiB GPU pages.** `CONFIG_LARGE_PAGE_SUPPORT=y` → `LARGE_PAGE_AUTO`, and
   `KBASE_HW_FEATURE_LARGE_PAGE_ALLOC` is enabled only for the Avalon tDRx family
   (`mali_kbase_hwconfig_features.h:156-186`, `mali_kbase_hw.c:88-97`).
5. **RT threads for the hot kernel paths.** `mali-gpuq-kthread` + `mali-kcpuq-kthread` promoted to
   `SCHED_FIFO` prio 2 (**V**/csf/mali_kbase_csf_scheduler.c:8983-8996, 9010-9013); page-fault/JIT/OOM
   workqueues converted to FIFO kthreads (`:9158-9198`, fragment:105); Linux process priority is
   re-mapped onto GPU group priority (`mali_kbase_csf.c:4347-4360`); HW supports 4 group priorities
   and per-queue priority ≤15 (`mali_base_csf_kernel.h:163-169`, `mali_kbase_csf.c:549,622`).
6. **Aggressively shortened suspend timeout.** `CSF_CSG_SUSPEND_TIMEOUT_CYCLES` = **150M cycles**
   vs upstream 3100M, under `CONFIG_MALI_MTK_TIMEOUT_OPT=y`
   (**V**/mali_kbase_config_defaults.h:202-218, fragment:98). INFER: directly targets the latency of
   the halt/suspend step we execute on every job.
7. **Reuse-window anti-thrash + tiler-heap reclaim.** JIT regions used within
   `jit_reclaim_timeout_ms` (default **1000 ms**) are skipped by reclaim
   (`mali_kbase_mem_linux.c:829-839`, `mali_kbase_mem.h:276`); tiler-heap reclaim runs at
   `DEFAULT_SEEKS+2`, batch 512, off-slot timeout 30 s/2048 pages, and MTK adds
   **page-fault-triggered forced reclaim** (`csf/mali_kbase_csf_tiler_heap_reclaim.c:29-35,416-424`).
8. **PBHA/SLC per-buffer cache-partition hints** written into PTEs via PDMA 8-bit PBHA
   (`mmu/mali_kbase_mmu.c:2486-2501`, `mali_kbase_mem_linux.c:475`, fragment:92).
9. **DVFS delegated, not local.** A "dummy" devfreq governor applies only thermal OPP caps
   (`platform/mtk_platform_common/mtk_platform_devfreq_governor.c:63-108`); real DVFS goes to GED
   with 3D/TA/COMP utilisation split and a 26 MHz perf-counter hint
   (`mtk_platform_dvfs.c:116-138, 379-392`), async DVFS (`backend/gpu/mali_kbase_pm_metrics.c:190-211`),
   runtime-PM autosuspend 100 ms default clamped to 10-25 ms + adaptive power policy
   (`platform/mt6993/mali_kbase_config_mt6993.c:51-56, 414-490`), bandwidth voting
   (`CONFIG_MALI_MTK_GPU_BM_2=y`, `mali_kbase_core_linux.c:5760-5764`).

## 4. Ranked optimization space

Ranked by measured share of the 12 ms/job service time, then by risk.

**P0-A — Decouple submission from completion (targets `wait` 51%).**
Today: `externalMethod` holds the context lock for the whole call
([K/PLJ110RenderService.cpp:463-472](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderService.cpp#L463)),
the engine re-takes the process-wide `metal_service_lock`, then polls fences in a `do{}while` for up
to 10 s with `poll_pause()` and `sleep_ms()` granularity ≥1 ms
([K/PLJ110CSF.cpp:201-224](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110CSF.cpp#L201)), and re-issues a
32 KiB GPU cache acquisition **on every spinning poll**
([K/PLJ110RenderEngine.inc:431-439](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L431)).
Playbook (f) uses two rings + interactive QoS; the vendor uses FIFO-2 kthreads and interrupts.
For us the minimum viable change is: allow ≥2 jobs in flight per connection, event/IRQ-driven fence
acquisition instead of polling, and a second priority class for display-critical work.
Expected: −3…5 ms/job. **Risk: high** (fence ordering, wedged-DMA quarantine) and the spec forbids
unverified fence/queue changes → single-variable A/B, one boot-arg gate.

*Update 2026-11-28: the in-flight half of this item is now a default --
`plj110if` (two jobs in flight on the publish/reap split) is default-on;
`plj110if=0` restores the depth-1 pipeline. Event/IRQ-driven fence
acquisition remains open; A/B now runs as default vs `plj110if=0`.*

**P0-B — Turn cache maintenance off *by proof*, not by assumption (targets 38%).**
`pre_cache`+`post_cache` = 4,626 µs/job on 59.2+33.5 MB. `plj110_gpu_coherent=1` already skips CIVAC for
exposed buffers but is documented as an unverified assumption
([K/PLJ110RenderEngine.inc:335-342](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L335),
`:466-468`, log `:522-523`; `V` shows the SoC is coherent: `of_dma_is_coherent` +
`CONFIG_MALI_MTK_COHERENT_DMA_BUF=y` for mt6993 only). Action: run a real snoop/coherency probe
(L2/SMMU config read-back + write-then-read race across CPU/GPU on WC, cached and imported IOSurface
memory), then either (i) widen the coherent path with evidence and delete the reach-set walks, or
(ii) keep maintenance and remove the opt-in. Today's state is simultaneously the top perf item and
the top correctness risk (`refactor-issues.md` CACHE-3, removed 2026-12-15; see git history). Expected: −2…4 ms/job.

*Update 2026-11-28: by user directive the default was flipped before
the proof completed -- `plj110_gpu_acelite` is default-on, so the coherent
CIVAC skip is active by default (`plj110_gpu_acelite=0` opts out;
`plj110_gpu_coherent=0` keeps ACE-Lite but restores per-submit
maintenance). The snoop evidence is now collected in production via
the `PLJ110 RENDER SNOOP` fence line and, under `plj110_coh_probe=1`, the
COH-PROBE per-class verdicts; stale>0 in either falsifies the claim
for that direction/class.*

*Update 2026-11-28 (later, same day): the default was reverted to
opt-in after on-device A/B/C boots convicted acelite -- B (acelite
only, `plj110if=0`) died at 133 s and C (both on) at 36 s, both
submission uncertain -> DeviceLost, while A (both off) survived.
`plj110if` stays default-on (it was not required for the failure). The
coherent skip returns to default-on only once the completion-path
root-cause fix is verified on device.*

**P0-C — Stop tearing down the address space per job (targets `start`+`retire` 7.3% + unlocks everything else).**
The constraint is structural: `map()`/`unmap()` refuse while `vm->attached`
([K/PLJ110RenderPageTable.cpp:96-97](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderPageTable.cpp#L96),
`104-105`), and `attached` is only false because submit detaches the AS
([K/PLJ110RenderEngine.inc:400](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc#L400),
`:460`; [K/PLJ110CSF.cpp:350-377](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110CSF.cpp#L350)). So mapping
cannot overlap execution, and each job pays 2× `FLUSH_CACHES 0x23304` L2+LSC plus 4 `idle_as()`
polls. The same hardware supports ranged, non-teardown invalidation (**V** item 1). Replace
install/detach with: keep AS installed per connection; on PT change issue `AS UPDATE` with
VA-range FLUSH_PT/FLUSH_MEM (invalidate-only on Avalon); make leaves editable while attached by
only writing invalid leaves and invalidating on unmap (we already satisfy the first half).
Expected: −0.9 ms/job directly, plus the enabler for P0-A/P1-A. **Risk: high** — wrong invalidation
= silent corruption; needs a page-table/TLB correctness test before flashing.

**P1-A — BO pool with aging (playbook (g), vendor item 3).**
Delete the per-alloc full-buffer `dc civac` scrub by keeping a pool of already-scrubbed WC blocks;
reuse before allocating; age out (~10 s) and reclaim under pressure. Also relieves the two ceilings
that currently break long runs (1,024 mappings at 65 s, 512 MiB budget in <1 min). Expected: −alloc
path per frame, +stability over 60 s+. **Risk: medium** (lifetime/still-mapped BO poisons the device,
[M/panvk/PLJ110PanVKMemory.c:80-89](/Users/tosasitill/ios_plj110/plj110/metal/General/panvk/PLJ110PanVKMemory.c#L80)).

**P1-B — Mapping economics: batch bind, O(1) handles, 2 MiB pages.**
One IOKit call per 4 KiB map op today; `bind_vm` already receives a batch from Mesa and loops it
serially ([M/panvk/PLJ110PanVKMemory.c:205-247](/Users/tosasitill/ios_plj110/plj110/metal/General/panvk/PLJ110PanVKMemory.c#L205)); leaf
lookup is O(3×1152) PA scans; five O(4096) resource walks per submit (row (e)); each PT table eats
16 KiB but indexes/cleans only its first 4 KiB
([K/PLJ110RenderPageTable.cpp:17-27](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderPageTable.cpp#L17),
`:125`), so the 1,152-table budget is 4× smaller than it looks. Vendor enables 2 MiB blocks for this
GPU family (item 4). Expected: removes map/unmap round-trips and the linear scans from the frame
path; raises VA capacity. **Risk: low-medium**, mostly ABI work.

**P1-C — Pipeline pre-warm + pack (playbook §4).**
Zero priming exists; compile is synchronous at first use and joined by the caller, and
`VkPipeline` is built at draw time. Port the mechanism, not the Adreno details: embed a
`.metallib` list in a plugin section, start a bounded background thread after the render server has
been up ~90 s, gate on desktop idleness (playbook: busy = >8 command buffers in 250 ms; 120 Hz idle
desktop ≈6), persist resumable `prime-*` progress, key entries on
runtime-build + Mesa `LC_UUID` so a rebuild does not silently reuse stale pipelines, and optionally
ship an offline pack. Expected: removes first-open stutter (folder / Control Center / lock screen)
rather than raising throughput. **Risk: low** (compile-only), but it competes for the boot-arg line,
which is at 607/608 bytes.

**P2-A — Tile/on-chip memory: transient + memoryless + honour `DontCare`.**
We advertise memoryless support, refuse tile shaders, and present evidence that full-size passes
round-trip system memory on load *and* store (`load1/store1`, 43 captured passes in rev212). Playbook
(e) is the same idea on GMEM; vendor item 7 shows how they manage the tiler heap under pressure.
Steps: stop storing where the consumer is `DontCare`, mark drawable-sized scratch attachments
transient/lazy so PanVK keeps them in the tiler heap, and reconsider `supportsMemorylessRenderTargets`
until it is actually implemented. Expected: removes whole-screen system-memory round-trips in blur /
platter passes. **Risk: medium** — spec §3 blocks unverified framebuffer/HSR changes, and the CC
platter bug is still open, so this must be measured against that bug, not around it.

**P2-B — Damage-aware present + direct scanout.**
`VkPresentRegionKHR` is accepted and ignored, render area is always full attachment, incremental
rendering is only tiler-OOM recovery ([damage-tracking-audit.md](/Users/tosasitill/ios_plj110/docs/graphics/damage-tracking-audit.md)
§2/§5); present still copies into the kernel flip buffer and composition is CPU
([display-backend.md](/Users/tosasitill/ios_plj110/docs/graphics/display-backend.md) §1.4). This is the remaining Task 7
work (client-surface direct scanout, hold enrollment, separate display fence, three-buffer queue).
Expected: removes one full-screen copy (1256×2760×4 ≈ 13.9 MB) per presented frame.

**P2-C — Priority/QoS + governor + suspend timeouts.**
No thread-priority code exists in the render paths (row (f)); the governor samples busy-ns every
50 ms with a 900 MHz floor ([K/plj110_gpu_dependencies.c:165-235](/Users/tosasitill/ios_plj110/plj110/kernel/src/bsd/dev/plj110_gpu_dependencies.c#L165));
`group_halt` waits up to 1 s while the vendor cut the equivalent suspend timeout to 150M cycles.
Adopt: raise the render/completion worker priority (playbook's interactive QoS), shorten our CSG
suspend/halt waits with a measured timeout, and feed DVFS from real per-engine utilisation.
Expected: tail latency (the 48 ms `T queue` max), not mean throughput.

**P3 — Metrics as the gate for all of the above.**
Add what the playbook's §"定位慢帧的耗时" specifies and we lack: the full stage chain with GPU
timestamps calibrated onto `CLOCK_UPTIME_RAW` and joined to the CPU stages, per-interaction A/B
pairs, separate static-desktop and lockscreen-transition rows, cache-build-id + warmup progress,
event retention window and dropped count, and an explicit FPS/stutter counter. Until then no P0/P1
claim can be called verified, and the queue-vs-GPU split inside `wait` stays unknown
(`refactor-issues.md`, removed 2026-12-15, named it unexplained).

## 5. Deliberately not copied

- Adreno-only machinery: GMEM/`sheng-fb-bgra`, Turnip debug overrides, the two `turnip-*.patch`
  files, AIR→SPIR-V→NIR→IR3, `sheng-gpu-preempt=2` ring semantics.
- SMMU/PFU batch-exclusive mapping and the 512-page TLBI threshold: we run the SMMU in bypass and
  the Mali AS has no per-page TLBI primitive in our driver; the equivalent is ranged
  `FLUSH_PT/FLUSH_MEM` (P0-C).
- The vendor `kbase` sources themselves — Android-side, license and ABI incompatible with XNU; we
  copy mechanisms only.

## 6. Bottom line

The playbook's mapping micro-rules are only partly transferable: we already satisfy (a)'s WC
allocation and (d)'s invalid-leaf-only fill, and (b)/(c) have no counterpart because we bypass the
SMMU. The transferable, evidence-backed headroom is elsewhere and quantified against us: the
synchronous submit-and-wait model (`wait` 51%), software cache maintenance over ~93 MB/job
(38%) which the vendor avoids by using the SoC's hardware coherency, and per-job address-space
teardown (7% plus the reason mapping cannot overlap execution). Those three are ~90% of measured
kernel service time. Tile-memory/transient attachments, damage-aware present and pipeline pre-warm
form the second tier, aimed at stutter, first frame and copies rather than throughput — and the CC
platter defect is still unattributed, so it must be treated as open regardless of any refactor.
Nothing in this report was run on the device; every number above is either a rev231/rev244/rev246
device log row or a code reading, and the ordering assumes we first land the metrics in §4 P3.


## 2026-11-28 acelite/plj110if submission-fault fix (B/C deaths)

C (both defaults on) died at kernel 35.759s and B (plj110if=0, acelite on) at
133.300s with the same chain: GPU submission uncertain -> session poisoned
-> backboardd Metal DeviceLost, screen dead, system alive. Root cause is
the pre-submit (CPU->GPU) coherent CIVAC skip: it skipped ~34 GB of cleans
in B with no probe coverage (H2 step c), and both deaths are hard GPU
faults from the GPU consuming stale CPU-written client data (C: CS
DATA_INVALID_FAULT; B: AS1 MMU fault at VA 0x40, whose reap then died in
fence-cache-acquire because the fault poisoned no_faults). NOT the cause:
the completion path itself - fence value, extract pointer and ACK words
are all read only after explicit invalidate/sync, the skip never covered
control memory, and dirty render page tables are still cleaned at publish
even with ACE-Lite. The GPU->CPU (post) skip is retained: the COH-PROBE
sampled 113936/113936 imported atoms matching in B. The fence-page SNOOP
staleness seen in B (growing count) is real but cannot strand a reap,
because every completion read invalidates first.

Fixes (this change): (1) publish pre phase always cleans CPU-exposed
client bytes; the coherent skip now applies to the post phase only.
plj110_gpu_coherent=0 still restores both phases; plj110_gpu_acelite=0 still
disables ACE-Lite entirely. (2) The packet body's SYNC_SET64 fence target
was hardcoded to slot 0 (+0x8000) since per-slot fences landed in
rev252cn: a paired job 2 wrote its fence into slot 0 while its reap
polled slot 1 - a guaranteed timeout, dormant only because pairs rarely
form. It now uses render_fence_offset(st->fence_slot) in both body
branches. (3) Pair formations are counted (pairs= in the RENDER ASYNC
stats line) so a device boot can prove the paired path was exercised.
Depth-2 also amplifies (1) without being its cause: job 2 is published
immediately after job 1, shrinking the CPU-write->GPU-read latency that
otherwise lets dirty lines drain (C died after ~521 jobs, B after ~2152,
at similar job rates).

Acceptance (device, logged boot, acelite + plj110if explicitly on,
plj110_coh_probe=1): survive the cold-boot import churn plus >=10 min of
app-switcher/scroll churn with zero "submission uncertain", zero CSF
fault lines, COH-PROBE imported stale=0, pre_skip_bytes=0, post_skip_avg
> 0, ASYNC failed=0 with pairs > 0, and GPUTS service/wait distributions
no worse than the acelite-on build beyond the restored pre_cache cost.


## 2026-11-28 round3: frontend-scope was a second pre-phase skip

The round3 acceptance boot (acelite=1, plj110_coh_probe=1, the coherent fix
and the heap-aging package in) died at kernel 32.824 s with the same
signature (AS1 MMU fault at VA 0, insert/extract delta 16, id=303) -
earlier than C (~521 jobs) and B (~2152). COH-PROBE reported
pre_skip_bytes=0, and that reading is exact but narrow: the probe's
step-c accounting (render_coh_pre_skip) counts only the coherent class.
The same windows showed cache-frontend-scope pre_skip_avg up to
16,953,160 B/job (134-job window): a second, independent publish-phase
skip, from the frontend cache scope (rev252bx, plj110_cache_scope=1, part
of the standard boot args). For every mapped imported CPU-exposed BO
whose host range was fully covered by a frontend-registered range with
no pending command buffer referencing it, publish skipped the fallback
clean entirely (render_scope_skips) - before even the plj110lc seed check.
Its safety rested on the frontend's per-command-buffer owner
enumeration naming every import a job can touch; the fallback walk it
bypassed exists precisely because indirect GPU references cannot be so
enumerated. The fatal context (backboardd, group 1) held 21 imported
BOs / 36 MB at death. The scope skip was large in every recorded boot
(A ~48 MB/job, B ~40 MB/job, C ~27-33 MB/job); A survived it with full
coherent maintenance and plj110if off, so it is not claimed to be the sole
cause in isolation - but it is the only remaining publish-phase skip
whose premise the design itself disclaims, and the project's own
acceptance bar ("no skipped pre stage clean bytes") already forbade
it.

Fix (this change): publish no longer skips on scope. The snapshot
feeds only the covered/uncovered accounting (covered bytes now land in
cache-scope-hold pre_avg) and the post phase, where the skip is
retained and has never fired (a job's own acquires are still held at
reap; post_skip_avg=0 in A/B/C/round3). Frontend protocol unchanged;
plj110_cache_scope=0 still disables the accounting. The remaining
pre-phase skips are the audited ones: write-combined BOs (uncached
mappings), plj110dc recorded ranges (cleaned in publish by
render_dirty_consume before the walk; the channel recorded zero
entries in round3) and the plj110lc seed (the IOSurface lock contract -
the platform's own CPU-write tracking, not an enumeration claim).

Suspects cleared this round: the post/reap scope skip (inert, above);
SNOOP stale=3/714 (GPU->CPU fence-page samples; every completion read
invalidates first, and the CSF fault precedes the completion wait, so
it cannot strand this reap); pairs=0 - pair formation needs a second
same-context/group job already queued when job 1's publish returns,
and the client's submit-then-wait pattern keeps the FIFO empty at
that instant (inflight_max=0 in every window), so plj110if's depth-2 is
structurally inert today and the earlier "depth-2 compresses the
latency ~4x" reading of C vs B is not supported; the per-slot fence
fix stays dormant but correct. Uncontrolled difference vs A: the
round3 plugin build also carried the heap-aging runtime (0105).

Revised acceptance (device, logged boot, acelite explicitly on,
plj110_coh_probe=1): cache-frontend-scope pre_skip_avg=0 in every window
with cache-scope-hold pre_avg risen to roughly the old skip+hold sum;
COH-PROBE pre_skip_bytes=0 and imported stale=0; zero "submission
uncertain", zero CSF fault lines; survive > 4.5x B's 133 s AND > 2x
B's 2152 group submissions under >=10 min of churn. pairs>0 is
dropped as a criterion until the client pipelines submissions. If the
signature still fires with both pre counters at 0, the next suspects
in order are the plj110lc seed coverage for writes that bypass IOSurface
locking and the heap-aging runtime's memory lifetime.


## 2026-11-28 per-client budget death (A image) and soft backpressure

A (both acelite and plj110if off, production shape) lost its screen at
168.372s by a third mechanism: backboardd hit the 1024 MiB per-client
budget (used=limit=1073741824). LIVE at the refusal: resources=2420,
wc=2246/919MiB, old30s=2233/649MiB. The growth pattern from the LIVE
series: ~1200 resources created during the first minute's animation
burst are never released afterwards; later churn allocates and releases
only recent blocks on top of that retained base. The kernel refusal is
recoverable by design (kIOReturnNoMemory, no handle published; the
kmod shim does not poison the device for it), and the frontend absorbed
331 refusals over 47s at the cap - 99% of them >=8 MiB heap-block
requests - before one 8 MiB request reached a native-metal path with no
OOM fallback and was escalated to DeviceLost. The budget therefore
worked as a cliff, not as a signal: nothing in the stack ever returns
the old set. (B's 42s episode is the same family, transient: a 4 MiB
refusal, brief DeviceLost spam, self-recovery because the session was
never poisoned.)

Implemented here (kernel): staged soft backpressure. At 7/8 of the
client budget, native allocations >=4 MiB (the heap-block class) are
refused with the same recoverable NoMemory; smaller allocations keep
the final 1/8 as runway; imports are exempt; the hard cap is unchanged.
plj110_gpu_soft_budget=0 disables. LIVE lines gain a cumulative soft=
counter and soft refusals log as "PLJ110 RENDER MEM: soft-budget". This
moves the survivable OOM signal ~128 MiB earlier and keeps the UI's
small-allocation lifeline open, but by itself it does not shrink the
retained set - it buys runway and an engagement point, not a cure.

The cure is frontend heap aging (follow-up, metal2vulkan layer - the
crates that decide vkAllocateMemory/vkFreeMemory over PanVK): release
fully-free blocks that have been idle for >30s (the same age the
kernel's old30s metric reports, so both layers agree on "old"), swept
(a) when a block becomes fully free and aged, checked on new block
allocations, and (b) immediately on OUT_OF_DEVICE_MEMORY: purge all
aged free blocks and retry the allocation once before surfacing OOM.
Kernel-side complement if aging proves insufficient: an ABI pressure
query so the heap can poll used/budget and age proactively at the soft
line instead of waiting for a refusal.

Acceptance (device, A shape - acelite and plj110if off - logged boot):
>=10 min of the churn profile that killed A at 168s (boot animation
burst, app switching, camera, scrolling), then continued mixed use.
Pass: zero DeviceLost/permanent presentation stop; LIVE for the
backboardd pid shows used plateauing below the hard cap with old30s
bytes FALLING after churn peaks (reclamation actually happening, not
just slower growth); soft= counter increments during peaks while
hard "RENDER MEM: budget" refusals stay at zero. With frontend aging
landed, additionally: a purge burst (window release bytes >> alloc
bytes in LIVE) follows the first soft refusal, and the same boot
survives >=3x A's 320s with used never reaching the hard cap.

### 2026-11-28 frontend heap aging landed (0105-heap-aging.patch)

Implemented in the metal2vulkan series as `0105-heap-aging.patch`
(memory.rs/work_counts.rs of the runtime crate), against the structure
actually there rather than the sketch above — three of the sketch's
mechanisms already existed and are unchanged: kept empty pooled blocks
beyond a pool's one already go after a 1 s quiet period (`Pool::stale`),
image spares already age at 10 s with a 64 MiB native cap, and the
allocation-failure path already purges every kept block and spare and
retries once (`place`'s `make_room`). The gap the A death actually
used is narrower: `Pool::stale` never takes a pool's *last* kept empty
block, so every pool retained up to one full block (8–64 MiB) for the
process's life — a burst's base, counted by the kernel budget the
whole time.

The patch adds `Pool::aged` / `Memory::age_aged`: a kept empty block
empty for `AGED_EMPTY_FOR` = 30 s (the kernel old30s age, so both
layers agree on "old") is freed even when it is its pool's last one,
counted apart as `FreeCause::KeptAged` (`WorkCounts::memory_frees`
.kept_aged; returned bytes are the same sweep's drops in
`device_memory_allocated` and the census's empty bytes). Sweeps: in
`place`, bounded at 4 blocks before a block is made — a release frees
at most two blocks, and a freed block that carries a buffer of
addresses first destroys it and parks the memory, so the allocation
path stays in that order — and unbounded in `age_spares`, the room
keeper's pass, which drains the rest off the allocation path. Two
deliberate exclusions: a block added with nothing placed in it (the
room `keep_room` made) carries no emptied time and is never taken —
it is standing room, one per pool, re-derived by `keep_room` itself;
and an aged image block is freed, not kept spare — a spare is for the
next dedicated image under its own 10 s rule, and a block that reaches
the aged sweep has already had both keepings.

Acceptance is the A-shape paragraph above, with one added read: the
frontend's `memory_frees.kept_aged` counter must move during the run
(the sweep engaging), alongside LIVE old30s bytes falling after churn
peaks.
