# NativeMetal V2 present (Phase 5, KP)

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

Device status (2026-12-10, boot 548): the kernel logged `native scan-out ON` with
slots 3 and 2 at 1256x2760, but the session has no `present queued` and no `flip`.
The desktop still used the framebuffer's CPU full-screen path. This does not
validate the scan-out hardware path. Root cause of the size mismatch: the
frontend asked ALLOC_SCANOUT for the drawable extent (1242x2760), the kernel
only allocates the panel extent (1256x2760) and refused, the refusal was
remembered as "no scan-out", and every present fell back to CPU_COPY; even
with a scan-out, `classify_source` refused any source not exactly panel-sized.
Fixed in `present.rs`: `scanout_create` allocates the panel geometry from
QUERY_CAPS2 for any request that fits inside it (larger is refused, not
cropped), and a source no larger than the scan-out classifies RESOLVE — the
COPY_IMAGE copies it 1:1 at the origin, never stretched; the uncovered strip
keeps the slot's prior contents. Host-tested
(`smaller_drawable_allocates_panel_scanout_and_resolves`, classification);
not yet device-validated. See the
[display performance plan](../../../../docs/graphics/nmv2-display-performance-plan-20261210.md)
for the measurement and staged plan.

Original status when written: host-checked only. The original path had not been
compiled against the iOS SDK or run on a device or kernel.
Code: `rust/plj110nm-ffi/src/device/present.rs` (state, classify, queue, stats), `objc/PLJ110NMV2Present.mm`
(presentDrawable mapping), kernel `PLJ110Render` v2 ops (`plj110/kernel`, `PLJ110ScanoutPool.h`).

## Path selection

Chosen per drawable in `plj110nmv2_present_drawable` (encode time) by `plj110nm_present_classify`:

| Path (`PLJ110NmPresentResult.path`) | Condition | Result |
|---|---|---|
| ZERO_COPY (1) | source flagged `SOURCE_IS_SCANOUT`, BGRA8, 1 sample, linear, scan-out size | the drawable is the scan-out; queued at commit. Not reachable from ObjC yet: no V2 texture is a scan-out. |
| RESOLVE (2) | other colour format in the resolvable list, 1 sample, no larger than the scan-out (1:1 copy at the origin, never stretched; larger is refused) | a meta COPY_IMAGE (BLIT_COPY_TEXTURE, destination = the scan-out view) is recorded into the buffer before commit, so it is part of the buffer's final submission. The present is queued after that submission. A source that is not a texture of this device is refused (counted). |
| CPU_COPY (3) | boot token `plj110_present_cpu_copy=1`, or no kernel scan-out | the drawable presents itself through CoreAnimation (`present`, `presentAtTime:`, `presentAfterMinimumDuration:`) once the buffer reports Completed. |
| REFUSE (0) | MSAA, scaling, compressed, unknown format | command buffer fails with NotPermitted; counted. |

Nothing is shown stale: a refused buffer never reaches the kernel.

### RESOLVE in detail

- Encode time (`plj110nmv2_present_drawable`): `plj110nmv2_cb_resolve_to_scanout` (PLJ110NMV2Encoders.mm) pushes a blit pass
  with one `BLIT_COPY_TEXTURE` record: `src` = the drawable texture's view, `dst` = the scan-out id
  (`SCANOUT_ID_BIT` set), size = min of drawable and scan-out width/height (the drawable extent for a narrower drawable). The emitter lowers it to
  `META_COPY_IMAGE` (contract section 4) with the scan-out as the write image.
- Plan time: `DeviceResolver::image` maps a scan-out id to an `ImageView` (`present::scanout_image`): linear BGRA8,
  the scan-out's width, height and stride, base address = the scan-out's GPU VA.
- Commit: the kernel-side present is queued with `PATH_RESOLVE` after the buffer's submission; the flip happens when
  that submission completes. A failed submission drops the copy and the present (never flips).
- Why at encode time: a present is queued after commit, and a committed batch cannot take new records. The copy
  therefore goes in before commit, into the same buffer.
- Refused and counted: a source that is not one of this device's textures, a format the copy cannot convert, or a
  size mismatch that would scale.

## Fences and timeline

- The present is queued in `plj110nmv2_present_committed`, right after the buffer's final submission is queued
  (its commit token). The display fence is published at queue time, not at GPU completion (contract section 5).
- `PRESENT_SCANOUT` binds the frame to its own kernel submission (`bound_submission`, never later than
  the newest queued one). The kernel flips when that submission completes.
- A failed or uncertain submission never flips: a failed commit is never queued; a kernel `NOT_READY`
  reply drops the present (`dropped_failed`).
- A commit held behind an event wait is deferred (at most 8; the oldest is dropped and counted). The pump
  (`plj110nm_present_pump`) runs after every committed present and retries deferred presents and deferred
  scan-out releases. `NO_RESOURCES` from the kernel (display queue full) also defers.
- Display timeline (FENCE_TIMELINE, id 1): `completed_value` = flips so far, `gpu_timestamp` = GPU timestamp of the
  last flip. Reported as `display_fence` / `display_gpu_timestamp` in the stats.

## Timing

- `presentDrawable:` (asap): `target_time_ns = 0`.
- `presentDrawable:atTime:`: the CoreAnimation media time is converted to mach-time ns as
  `now_mach + (t - CACurrentMediaTime())`; a time already past gives 0.
- `presentDrawable:afterMinimumDuration:`: `min_duration_ns`.
- The kernel's reading of `target_time_ns` (mach ns) is not verified on hardware.

## Counters

Kernel-side (`plj110nm_present_stats`, `PLJ110NmPresentStats`): `zero_copy`, `resolved`, `cpu_copied`,
`dropped_failed`, `dropped_refused`, `deferred`, `queued`, `kernel_flipped`, `kernel_dropped`,
`kernel_superseded` (from the PRESENT reply), `display_fence`, `display_gpu_timestamp`.

Frontend-side, one status fragment after the V2 status line (`plj110nmv2_present_status`):
`present: drawables= queued= deferred= cpu_copy= dropped= refused=`.

## Boot tokens

- `plj110_metal_native=1`: selects the V2 line (existing gate).
- `plj110_present_cpu_copy=1`: read by the frontend (`kern.bootargs`, exact token) and by the kernel
  (`PLJ110Framebuffer.cpp`, native scan-out off). Every present takes the CPU_COPY path.
- The kernel scan-out is on only with `plj110_metal_native=1` and `plj110_present_cpu_copy` not 1, and only when the
  framebuffer stride matches the LK slot (5120).

## Kernel operations (PLJ110Render v2)

- `ALLOC_SCANOUT` (16): request `{abi 2, BGRA8 (80), width, height, linear}`; reply gives the
  handle, stride (5120), `bytes` (one LK slot, 5120 x 2784) and the slot index. At most two (LK reservation
  slots 3 and 2). The frontend maps it GPU read/write with `OP_MAP` at a 2 MiB-aligned VA.
- `PRESENT_SCANOUT` (21): request `{scanout handle, submission_id (0 = newest queued), present_id,
  target_time_ns, min_duration_ns}`; reply gives `display_fence`, `bound_submission`, `queued`, the
  `flipped`, `dropped`, `superseded` counters and `shown_scanout`. `NO_RESOURCES` = queue full (retry);
  `NOT_READY` = failed/uncertain context (drop); other errors are refused and counted.
- `RELEASE_SCANOUT` (22): refused while mapped or on the panel. The frontend unmaps first; a scan-out still on the
  panel is kept and retried by the pump (or released by the kernel at client close).
- `FENCE_TIMELINE` (18): query of timeline 1 (display).
- `QUERY_CAPS2` (20): ext reply with `scanout_count`, width, height, stride, format, `scanout_bytes`, `display_hz`.
  `afbc_scanout` stays 0 until hardware proves it.

## 90 Hz conclusion

- The kernel cadence accepts only 60 and 120 Hz (`PLJ110DisplayCadence.h`, `plj110_display_cadence_supported`).
  Automatic selection picks 120 only when the TE period is below 9100 us, else 60. The cadence header notes
  these are software notification rates and do not prove a panel mode was applied.
- So `display_hz` from QUERY_CAPS2 is 60 or 120. 90 is not a mode the display path can produce.
- 90 fps does not map to whole vsyncs on either rate (120/90 = 1.33, 60/90 = 0.67), so a 90 fps request gets
  uneven flips (judder). Frame pacing should target 60 or 120: `presentAfterMinimumDuration:` 1/60 or 1/120 s.
- Pacing is the client's `presentAtTime:`/minimum-duration; the kernel flips on the next display tick at or after the
  target, not at a requested time.

## Device seam

`rust/plj110nm-ffi/src/device.rs`, block `KP (Phase 5 present)`: the only `Device` accessors present.rs uses.
- `present_call`: one kernel operation through the backend ops table (v2 present operations).
- `present_kernel_submission(token)`: the kernel submission id of a commit token; `None` = held, `Some(Err)` = failed.
- `present_va_alloc` / `present_va_free`: GPU VA for scan-out maps.

present.rs keeps its registry (per-device state) outside `Device`, so the device struct has no present field. The
ObjC side touches only the `plj110nm_present_*` exports and `plj110nm_scanout_*`. Whoever owns device.rs may move these
accessors if the semantics above stay.

## Untested

Everything runs only on the host. Not checked:
- `PLJ110NMV2Present.mm` has not been compiled against the iOS SDK (the host script does not build objc/*.mm).
- No scan-out has been allocated or flipped on hardware; LK slot 3 has not been used.
- RESOLVE is host-tested only (emitter dst VA, device view, queue after submission, drop on failure). The on-device COPY
  into the scan-out has not been run. REFUSE fails the command buffer. ZERO_COPY is not reachable from ObjC yet.
- `target_time_ns` units, `superseded` semantics, and how a CAMetalLayer drawable interacts with a scan-out.
- Scan-out destruction at device close (relies on kernel client-close cleanup).
- Deferred retry timing under real event waits.
- The 60/120 Hz display cadence on the panel.
