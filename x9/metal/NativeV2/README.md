# NativeMetal V2 (Mali) — X9 direct Metal line

Status: **Phase 1 skeleton, host-tested only.** Branch `feat/native-metal-v2`.
Selected at run time by boot token `x9_metal_native=1`; without it the legacy
metal2vulkan/PanVK line in `../General` runs unchanged.

```
Apple Metal API (backboardd / SpringBoard / QuartzCore / apps)
   │
objc/X9NativeMetalV2.mm     dynamic _MTLDevice subclass "X9NMV2MetalDevice", queues, command buffers, events
objc/X9NMV2Backend.mm       the only IOKit seam: SweetX9Render user client -> X9nmBackendOps
   │  x9nm_* C ABI v0 (objc/x9nm.h)
rust/x9nm-ffi               device, shared render group, CS ring, submission timeline, event holds
rust/x9nm-plan              CommandPlan arena + checked reader, fence/event tables, VA allocator, CSF encoder, emitter
rust/x9nm-schema            generated #[repr(C)] bindings
schema/*.schema             the four contracts (single source of truth; tools/gen_schema.py)
   │
SweetX9Render (kernel, unchanged in Phase 1: ABI v1 ops 0-14; v2 ops 15-20 specified in rpc_protocol.schema)
```

Reference design: UniXNU/NativeMetal `f884d7ea` (NativeMetal V2, not AdrenoMetal). Only
contracts and structure are carried over; no Adreno code (IR3, PM4, UBWC/GMEM, GOP) is used.

## What Phase 1 contains

| Piece | State |
|---|---|
| Four contracts (`schema/`), C headers + Rust bindings generated | done; `gen_schema.py --verify`: 182 layout rows agree across JSON, cc `offsetof`, Rust `offset_of!` |
| `x9nm_*` C ABI v0 (26 functions) | done; `check_ffi_header.py` keeps `objc/x9nm.h` in step |
| Queues decoupled from CSG slots | done in user space: one render group per device, queues are planner FIFOs (kernel lease model is Phase 4) |
| Empty / sync-only command buffer -> real CSF submission (1 NOP word; kernel adds CALL/WAIT/SYNC_SET64) | done, mock-kernel tested |
| MTLEvent / MTLSharedEvent: wait-before-signal holds, per-queue commit order, CPU signal releases, listeners | done, mock-kernel tested; cross-process handles are P2 |
| Bounded fence wait (30 s, `NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS` clamped 1–120 s) | done |
| Device reconciliation (`docs/reconciliation/MTLDevice.tsv`) | 340 selectors, 100 % classified (real 258 / holder 40 / honest-no 42), 44 implemented |
| Encoders, resources, compiler, present | refused honestly (nil encoder / refused commit), counted in `x9nmv2_status` |

## Checks

```
tools/run_host_checks.sh     # gen_schema --verify, check_ffi_header, reconcile --check, cargo test -D warnings
```

The ObjC++ files need the iOS SDK (Mac build through `x9/build/scripts/build-general-metal.py`,
which also runs the schema/header checks). **They have not been compiled yet.**

## Known facts that shape later phases

- A new-line draw needs Phase 3 (AIR->NIR->Mali) and Phase 4 (encoders). Until then the
  64x64 triangle probe can only pass on the legacy line; Phase 1's device acceptance is the
  self-test (`X9 NMV2: selftest PASS`).
- iOS 16.7's Metal.framework predates `MTLResidencySet` and the MTL4 protocols (iOS 18+). The
  ResidencySet object will exist for the contract, but no iOS 16 client calls it.
  The `ios16` column of the reconciliation table stays `unverified` until it is filled from the iOS 16.7 SDK / dyld cache.
- The bundle can carry only one Rust runtime, so `x9nm-ffi` is linked as an rlib into the existing
  bridge staticlib (`extern crate x9nm_ffi` in `../General/bridge/NativeMetalBridge.rs`). Phase 6
  removes metal2vulkan/PanVK, and x9nm-ffi then becomes the staticlib itself.
- NativeMetal's `cpp/air-to-nir` is MIT, and everything except `ir3_pipeline.cpp` is a Mesa-NIR front end
  (bitcode reader, AIR metadata, AIR->NIR). It is the starting point for Phase 3, with the Panfrost/Bifrost
  backend in place of IR3.

## Revision numbering

New-line plugin revisions use their own range starting at **2001** (legacy line: ≤ 1999).
No new-line plugin has been built yet.
