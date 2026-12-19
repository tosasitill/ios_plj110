# ABI Map — Seven Layers

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

- Audit date: 2026-11-02, HEAD `5b3caad`
- "ABI" here means any boundary with a stable or de-facto contract: a versioned struct
  set, a vtable, a C symbol set, or a build-time manifest. Internal C++ calls are listed
  only where they are the real contract.
- Status values: `PRESENT` (contract exists and is used), `IMPLICIT` (contract exists but
  is unversioned), `ABSENT` (no boundary; direct calls).

```
+--------------------------------------------------------------+
| 7. Plugin / manifest      plj110_render_external_manifest.h       |
+--------------------------------------------------------------+
| 6. Display / scanout      IOMobileFramebuffer + LK GUI        |
+--------------------------------------------------------------+
| 5. Kernel render + CSF    PLJ110RenderABI (12 selectors)          |
+--------------------------------------------------------------+
| 4. Native GPU service     PLJ110RenderTransport / PLJ110RenderResources|
+--------------------------------------------------------------+
| 3. Vulkan driver          PanVK v14 + pan_kmod_ops            |
+--------------------------------------------------------------+
| 2. Translation            metal2vulkan (Metal -> Vulkan)      |
+--------------------------------------------------------------+
| 1. Metal runtime          Metal.framework façade (nmb_* ABI)  |
+--------------------------------------------------------------+
```

---

## Layer 1 — Metal runtime façade

- Boundary: Objective-C Metal classes + C symbols `nmb_*` (`NmbBuffer`, `NmbTexture`,
  `NmbCommandBuffer`, `NmbQueue`, ...).
- Producer: `NativeBridgeMetalFrontend.mm`, `NativeMetalObjects.rs`,
  `NativeMetalExtras.rs`, `NativeMetalBridge.rs`.
- Consumer: applications and system frameworks linked against the Metal shim.
- Contract: `NativeMetalBridge.h`, `NativeMetalObjects.h`, `NativeMetalExtras.h`.
- Versioning: none (`IMPLICIT`); symbols exported with fixed signatures.
- Data crossing: opaque pointers, `MTLTextureDescriptor`/IOSurface planes, bytes and
  strides; no GPU handles.
- Status: `PRESENT`.
- Coupling notes: the façade decides nothing about routes; it forwards to metal2vulkan.
  IOSurface identity is carried here (`nmb_texture_new_on_surface`) and lost after import.

## Layer 2 — Translation (metal2vulkan)

- Boundary: Rust API of `metal2vulkan-runtime` (`CommandBuffer::commit`, texture/buffer
  plans, `HostPageTexturePolicy`).
- Producer/consumer: Layer 1 calls in; Layer 3 (Vulkan) is called out.
- Contract: Rust types plus the semantics documented in `in_place.rs` and
  `linear_plan.rs`; route verdicts (`Verdict`, `ShadowCause`, `Refusal`) are the
  observable policy surface.
- Versioning: crate version / source pin only (`IMPLICIT`).
- Data crossing: `VkImage`/`VkBuffer` handles, host pointers, row pitches, verdicts.
- Status: `PRESENT`.
- Coupling notes: the six texture routes are decided here (`call-graph.md` §2). The
  downstream native ABI cannot express "this is an IOSurface plane".

## Layer 3 — Vulkan driver (PanVK v14 + pan_kmod)

- Boundary (external): Vulkan 1.x entrypoints implemented by PanVK.
- Boundary (internal, the real contract): `struct pan_kmod_ops` in
  `plj110/metal/General/panvk/PLJ110PanVKMemory.c:256` and the `plj110_pan_kmod_*` / `plj110_panvk_*`
  helper symbols.
- Producer: Mesa `panvk_vX_device.c`, `panvk_image.c`, `panvk_device_memory.c`,
  `csf/panvk_vX_gpu_queue.c`.
- Consumer: the PLJ110 backend `.c` files.
- Contract fields: `bo_alloc`, `bo_free`, `bo_import`, `bo_export`, `bo_mmap`,
  `flush_bo_map_syncs`, `bo_wait`, `vm_create`, `vm_destroy`, `vm_bind`, `vm_query_state`,
  `query_timestamp`, `dev_query_user_va_range`, `dev_destroy`.
- Versioning: Mesa source pin `300b5fd7…`; no runtime version negotiation (`IMPLICIT`).
- Data crossing: BO handles (opaque pointers), VM ops, host pointers, `PLJ110RenderCaps`.
- Status: `PRESENT`.
- Coupling notes: any new GPU feature must be expressed in this table; kernel-only changes
  cannot add capability. fd import/export are `ENOTSUP` by design.
- PanVK-side PLJ110 hooks: `plj110_pan_kmod_create_native` (`PLJ110PanVKSync.c:307`),
  `plj110_pan_kmod_csif` (`PLJ110PanVKMemory.c:359`), `plj110_panvk_group_submit`
  (`PLJ110PanVKQueueBridge.inc:52`), `plj110_pan_kmod_group_check` (`PLJ110PanVKMemory.c:364`),
  `plj110_pan_kmod_import_host` (`:384`).

## Layer 4 — Native GPU service transport

- Boundary: `plj110_render_open` / `plj110_render_call` / `plj110_render_map_buffer` /
  `plj110_render_unmap_buffer` / `plj110_render_submission_cache_atom` in
  `plj110/metal/General/PLJ110RenderTransport.{c,h}`, plus the userspace registry
  `PLJ110RenderResources.{c,h}`.
- Producer: Layer 3 backend.
- Consumer: kernel IOService via `IOExternalMethodDispatch`.
- Contract: exact caps validation in `plj110_render_open` (fields must match expected
  layout), `struct PLJ110Render*` request/response copies.
- Versioning: `PLJ110_RENDER_ABI` inside each struct (`PRESENT` for ABI word; no struct size).
- Data crossing: file-scoped connection, 12 selectors, struct copies only. No shared ring.
- Status: `PRESENT`.
- Coupling notes: `PLJ110RenderResources` is a userspace VA allocator that currently has no
  external user besides itself (`grep` found no call sites in the factory or PanVK), so it
  is dead weight or a reserved seam.

## Layer 5 — Kernel render + CSF

- Boundary: `PLJ110RenderService::operation()` selectors and the engine vtable
  `PLJ110RenderEngine` in `PLJ110RenderKernel.h`.
- Producer: Layer 4.
- Consumer: `render_submit` / `render_wait` (`PLJ110RenderEngine.inc`), and beneath it the
  CSF resident/queue layer.
- Contract:
  - Requests: `PLJ110RenderCaps`, `PLJ110RenderAllocation`, `PLJ110RenderBuffer`, `PLJ110RenderMapping`,
    `PLJ110RenderCacheRequest`, `PLJ110RenderGroup`, `PLJ110RenderSubmission`, `PLJ110RenderWaitRequest`.
  - Reply: `PLJ110RenderCompletion` (group, submission_id, completed_id, status,
    fault_status, exception_type, fault_address, reserved).
  - Engine vtable: caps, context_open/close, map/unmap, group_create/destroy, submit,
    wait, cache, timestamp, quiesce.
- Versioning: `PLJ110_RENDER_ABI` in each request (`PRESENT`).
- Data crossing: structs plus GPU VA and fence values. No pointers except host import
  addresses (validated as user task addresses).
- Status: `PRESENT`.
- Coupling notes: `Submit` is synchronous (see `refactor-issues.md` API-1/2, removed 2026-12-15; see git history), and the
  global `metal_service_lock` is taken inside this layer (`PLJ110CSF.cpp:657`).

## Layer 6 — Display / scanout

- Boundary A: IOMobileFramebuffer client contract implemented by `AppleCLCD`
  (`swap`, `present`, `clientMemoryForType`, `addClient`/`removeClient`).
- Boundary B: the LK GUI submit contract (`plj110_lk_gui_present`, `plj110_lk_gui_busy`,
  `plj110_lk_gui_probe`) implemented over the bootloader's DSI/mutex buffers
  (`pe_serial.c:734-738`; `plj110_lk_console.h`).
- Producer: display workloop (`vsyncFired`) and the desktop worker thread.
- Consumer: panel hardware via LK-programmed DSI/mutex.
- Contract: swap record layout (`PLJ110_FB_SWAP_REC_SIZE 0x46c`, 4 layers), surface
  registry (`PLJ110Surface` with `scanoutPhys`, `bytesPerRow`, `offset`), and the fixed LK
  buffer geometry (5120×2760, 1280-wide panel window).
- Versioning: none (`IMPLICIT`); the swap record offsets are hard-coded.
- Status: `PRESENT`.
- Coupling notes: display consumes CPU memory (framebuffer/copy), not GPU VA. There is no
  ABI by which the GPU can hand a render target to the display controller.

## Layer 7 — Plugin / manifest

- Boundary: generated kernel header `plj110/kernel/generated/plj110_render_external_manifest.h`,
  consumed at boot to validate the userspace plugin bundle (SHA-256, byte size, path).
- Producer: the build (`plj110/build/build.py`, allowlist generator; the iOS 27 flow drives the same header through `./plj110`).
- Consumer: kernel plugin loader.
- Contract: exact bundle identity; any rebuild of the plugin requires regeneration
  (commits `f03f53d`, `5b3caad` are allowlist regenerations for revisions 228/229).
- Versioning: revision number in the build invocation (`PRESENT`, coarse).
- Status: `PRESENT`.
- Coupling notes: this is the strongest build-time ABI in the stack and the most common
  breakage point when kernel and userspace are built separately.

---

## What crosses each boundary (data-flow view)

| Boundary | Handles | Pointers | Version word | Async channel |
|---|---|---|---|---|
| 1 → 2 | Obj-C objects, IOSurface, bytes/strides | yes | no | command buffers |
| 2 → 3 | VkImage/VkBuffer, host ptr, pitch | yes | no | Vulkan queue |
| 3 → 4 | BO/VM handles, host ptr | yes | `PLJ110_RENDER_ABI` | none (synchronous) |
| 4 → 5 | 12 selectors, structs | host address only | `PLJ110_RENDER_ABI` | none |
| 5 → 6 | none | no | no | none |
| 6 → panel | CPU pixels / LK buffers | physical addresses | no | TE |
| 7 → 5 | bundle hash/size/path | no | revision | none |

## Deliberate non-ABIs

- `PLJ110RenderKernel.h` internal structs (`PLJ110RenderResource`, `PLJ110RenderContext`) are kernel
  private and must not leak.
- `RenderCachePlan`, `RenderOwner`, `ResidentSession` are internal implementation state.
- `plj110_gpu_desktop` / `gpu_owned_request` are kernel-internal C symbols shared
  between the worker and the old compute path; they are not a userspace ABI.

## Gaps that matter for decoupling

1. No async completion ABI at layers 4/5 (`Wait` is a history lookup).
2. No resource-set input at layer 5, so cache policy cannot be scoped per submission.
3. No display-consumable GPU VA at layer 6; display only sees CPU memory.
4. No structured route verdict at layer 2; routes are internal enums and counters.
5. Layer 7 is a hard build pin, so decoupling layers 1–6 still requires a coordinated
   build for any kernel-side change.
