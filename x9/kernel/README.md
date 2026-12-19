# X9 kernel overlay

> **状态更新 · 2026-12-18 r2156：** 下文「r2103 tzinit panic、根盘重建未启动」已过时；r2136/r2156 已刷 boot_b 并开机无 panic。当前状态见根 README。

This directory is the source of truth for the X9 kernel overlay. Two build flows
consume it:

- **iOS 16 (old line, still buildable):** the frozen SWEET XNU object tree (XNU
  `8796.141.3` plus the sweet/topaz lineage through patch 0185) relinked with X9
  overlay objects by `x9/build/build.py`, driven by `recipe.json` and
  `link-order.txt`. Its full builds report **104/104 overlay objects, including 3
  prebuilt objects**. That count is a host-build result, not a device feature claim.
- **iOS 27 (current):** the `src/` files listed in `x9/xnu/ios27/sweet-overlay.list`
  are copied verbatim into the prepared xnu-12377 tree, then `0004-x9-sweet.patch`
  and the patch table in `x9/build/plj-boot.sh` are applied (`./plj`; see
  [`../xnu/README.md`](../xnu/README.md)).

## What was verified on iOS 27

The archived r94 device boot (24A446) entered the graphics session and reported
a writable APFS container. That does not establish working call audio,
fast-charge negotiation, or sensor capture. The later offline regressions cover
stale modem messages, charge detach handling, and sensor-request retirement; the
updated source has not been validated on device. The newest candidate, r2103,
panicked in tzinit because the Data volume of the new 32 GiB root was empty; the
root was rebuilt and has not been booted yet (see [`NOTES.md`](../../NOTES.md)
section 1). See also the [device record and host regressions](../../README.md).

| Path | Contents |
| --- | --- |
| `src/` | Overlay sources and headers at their XNU-relative paths |
| `generated/` | Generated inputs (CSF firmware, compute/desktop programs, plugin allowlist, private runtime manifests) |
| `recipe.json` | Compile templates, source/template/prebuilt selection and exact link/strip commands |
| `link-order.txt` | Exact link order: `xnu:<frozen-tree object>` or `x9:<overlay object>` |
| `prebuilt/` | Objects whose original compile command was not recorded |

Placeholders in `recipe.json`: `{DEVELOPER_DIR}` (Xcode), `{DXB}` (the frozen
XNU build tree, including `EXPORT_HDRS`, `fakeroot` and source headers), `{SRC}`
and `{GEN}` (this directory).

## Origin and prebuilt boundary

Imported on 2026-11-01 from `pan220-batched-cache-ranges` with
`x9/build/scripts/collect-build-inputs.py`. Before that, candidates copied the
previous image and recompiled only changed objects; the original 57 objects came
from 15 candidate directories (pan111 through pan220). Sources were recovered
from compiler depfiles, debug information or recorded commands. Historical
object counts are not current counts.

Three objects currently use `prebuilt/` without a reconstructable compile
command: `prng_random.o`, `sweet_early.o` and `start.o`. Editing their source has
no effect until a compile command is reconstructed and the object moves into the
normal recipe. `sleh.o` has a recipe entry and is not one of the three counted
prebuilt objects.

`x9/xnu-patches/` no longer exists (see git history). XNU source changes live in
`x9/xnu/ios27/` (iOS 27) and `x9/xnu/ios16/` (iOS 16); overlay changes live in
`src/`, plus `recipe.json` and `link-order.txt` for the iOS 16 flow.

## Current build and plugin contract

Current status, candidates and fixed inputs are in
[`../../NOTES.md`](../../NOTES.md). iOS 27 build commands are in
[`../build/PLJ.md`](../build/PLJ.md); the iOS 16 build contract is in
[`../BUILD.md`](../BUILD.md).

The generated Metal allowlist currently names plugin revision **2103**. Plugin
binaries are not linked into the kernel or boot.img: they are staged through the
mailbox and installed on the iOS root. A revision/hash change requires a matching
mailbox/root package; an unchanged allowlist needs no staging.
