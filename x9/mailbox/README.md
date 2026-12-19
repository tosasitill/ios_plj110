# PLJ110 plugin mailbox

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

The Metal/PanVK plugin bundles are not in the boot image. They are delivered
through a device-specific reserved area (the safe slices listed in
`mailbox-manifest.json`) backed by two pinned, immutable Android files. Only
listed slices are ever written; the manifest and both files are inputs for every
later update.

## Contract

A candidate carries its extent map, the protected reservations and an exact
path/length/SHA-256 allowlist (`plj110/kernel/generated/plj110_render_external_manifest.h`,
matching `plugin-package/mailbox.json`). At XNU startup, before the original
launchd, the kernel verifies the mailbox contents against that allowlist,
installs absent versioned plugin files on the iOS root, then re-checks the installed
files before enabling Metal discovery. Existing conflicting files are kept;
leftover `.plj110-update-tmp` files may be removed on retry. A failed update leaves
discovery disabled. A candidate whose plugin files are already installed
exactly does not need the mailbox.

## When to stage

Only when a build produced a **new plugin package** (a new `--revision` or
changed plugin hashes; plugin rebuilds are not byte-reproducible). A kernel-only
rebuild with an unchanged allowlist header needs no staging. A kernel is paired
with exactly one plugin payload: booting it against a mailbox holding another
payload disables Metal (black or stuck-at-logo screen).

## Staging (Android running, device attached)

```bash
PLJ110_SERIAL=<serial> python3 plj110/mailbox/update.py plj110/out/<name>
```

The root preflight is never skipped: by default it runs
`plj110/tools/check_plaintext_root.py` against `root_manifest` from
`plj110/build/local.json` (serial, pin+immutable, inode, FIEMAP, userdata geometry,
dm route, live HFS or APFS UUID/geometry). `--root-manifest` or `--root-check <script>`
override it. The preflight and updater resolve the physical partition from Android’s
`by-name/userdata` link rather than assuming a stable UFS `sdX` letter.
They check partition identity and the dm-default-key route; with the root
manifest they also require the live GPT UUID and geometry to match.
The updater verifies mailbox identity, invalidates the commit
marker, writes only mapped slices with old-content checks and raw readback, then
publishes the marker. It never scans the iOS root volume or writes a boot
partition. The owner then boots the candidate's `boot.img` by hand. On iOS 27,
`./plj110 update` performs this staging for the package paired with the current
allowlist (`./plj110 status`; see `plj110/build/PLJ110.md`).

For 24A446, the updater also checks the SystemOS mapping and requires the
container size to cover the full root including any extension. The arm64e
NativeV2 package carries the versioned PLJ110GeneralMetal bundle; the SIL build
(`plugins-sil-<rev>`) also carries the four ExclaveOS `SILManagerAssets` files named
in the allowlist (see `plj110/xnu/ios27/README.md`). The pairing record is
`plj110/out/plj110.json` (`./plj110 status`); current status is in
[`NOTES.md`](../../NOTES.md). Confirm the candidate's `mailbox.json` and
check the installed files when verifying the iOS boot.
