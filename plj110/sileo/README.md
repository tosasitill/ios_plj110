# PLJ110 Sileo / storm 包管理前缀

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## iOS 27 本体打包（主机验证，未验收启动）

本地源码和发布资源都使用 Sileo 2.5.1。精简 X9 缺 ibtool 时，使用
[同版本官方 release](https://github.com/Sileo/Sileo/releases/tag/2.5.1)
的 `org.coolstar.sileo_2.5.1_iphoneos-arm.deb`，本轮下载 SHA-256 为
`85f4d93ce78d2a84b776abf91adcbdac41746e751aa3506daaceddabfbf38599`。
将包解到私有输出目录，给 `build-sileo-app.py` 传入
`--compiled-ui plj110/out/ui251/Applications/Sileo.app --out <新目录>`。
只复用编译好的 storyboard、NIB、Assets.car、PNG 和许可证。本体从本地适配源码编译，
本地化从 Sileo/Sileo 合并。保留旧产物后将新目录放到
`plj110/out/sileo-app-24A446-arm64e`，用签名后的 SILEO_SHA256 更新
`rootexec/callers.json` 中唯一的应用记录。每次重签都须同步核对。

打包入口检查整包签名、入口 NIB、三库 install name、架构和签名，以及 fresh
giveMeRoot 与已签包内文件一致。PID1 按内容标识发布应用并刷新 LaunchServices。
只有已知的旧 r2193 helper 且属主、模式、大小和摘要全匹配时才原子替换；
其他冲突保留并报告。设备验收需分别检查三库、应用、helper 的安装结果和实际 UI。

> **iOS 16.7.16（20H392）旧线（2026-12-15 标注）：** 本页的约束、前缀布局与主机构建都针对 iOS 16
> （`arm64-apple-ios16.0`、`/private/var/plj110/jailbreak/20H392/`、HFSX 根）。当前目标 iOS 27（24A446）
> 没有对应的 storm 包验收；下文「现行系统」「NOTES.md」引用均指当时的 iOS 16 状态与旧 NOTES（`git show 27ab81a0:NOTES.md`）。

机主决策（2026-11-27）：包管理前缀不用 Procursus 的 `/var/jb`，用自有前缀
**`storm`**。本文是该前缀的布局规格与落地阶段定义；实现状态逐项标注，
未上机验证的结论一律写「待上机判别」并给出判别方法，不把设计当验收。

## 1. 约束（本项目实测事实）

| 事实 | 出处 | 对布局的影响 |
| --- | --- | --- |
| iOS 16 根盘是 `userdata` 内 pinned/immutable 的 32 GiB HFSX extents，由 `ufsroot0` 挂载（iOS 27 根为同样 pinned 的 32 GiB APFS 容器，见 [`AGENTS.md`](../../AGENTS.md) 第 5 节） | 当时的 NOTES（旧 `NOTES.md`） | 根盘新增文件只能走 mailbox pinned root-manifest 的专用 extent 流程（preflight + 回读校验）；落盘后不可变 |
| 根盘文件 staging 是唯一已确立的新增系统文件通道（AppSync runtime、蓝牙诊断 dylib、Metal 插件都走它） | `plj110/appsync/README.md`、`plj110/mailbox/` | bootstrap 的只读部分必须做成可 stage 的 root payload |
| dpkg/APT 运行时需要持续可写状态：`var/lib/dpkg/status`、lock、`var/cache/apt`、源列表 | dpkg/apt 通用语义 | 可变状态不能放进 immutable extents，必须落在可写卷 |
| Data 卷在线：SpringBoard、应用容器、`/private/var/mobile/...` 读写均在当时的 iOS 16 系统上工作 | 旧 `NOTES.md` §1 会话记录、`plj110/appsync/jbctl.m`（对 `/private/var/mobile/Containers/...` 的实际操作） | 可变状态的候选落点是 Data 卷 |
| 本机启动链（LK → PLJ110）与分区布局里没有 Procursus 式独立 preboot 卷的任何记录 | 全树检索无 preboot 挂载/卷证据 | Procursus 的 `/var/jb → /private/preboot/<hash>/procursus` 映射在本机无对应物，不采用 |
| 内核 AMFI/Sandbox 为非强制；exec 时按构建 manifest 的 size/SHA256 核对运行库后才注入 DYLD 环境 | `plj110/appsync/README.md`、`plj110/kernel/src/bsd/kern/plj110_appsync_env.inc` | 未签名/自签二进制「能执行」的门槛低于正规越狱；新工具沿用哈希核对思路做调用方校验 |
| 现有 PLJ110 越狱用户态前缀 `/private/var/plj110/jailbreak/20H392/` 已被内核哈希合同（`plj110_appsync_runtime.inc`）绑定 | `plj110/appsync/manifest.py` | 不迁移、不改名；storm 与之并存（见 §4） |

## 2. 前缀布局

公开前缀名：**`storm`**。所有包、二进制的编译/配置路径只使用公开路径
`/var/storm/...`（规范形 `/private/var/storm/...`）；真实落点不进任何包元数据。

```
/private/var/storm                        公开前缀（符号链接，随 root payload 一起 stage）
  -> /private/var/mobile/Library/PLJ110Storm/current
/private/var/mobile/Library/PLJ110Storm/      真实树（Data 卷，可写、持久）
  <version>/                              版本化完整树：usr/ etc/ var/ Applications/ Library/
  current -> <version>                    prep/helper 原子切换
/private/var/plj110/storm/payload/<version>/  只读源（根盘 staged payload，prep 的同步来源）
```

- **为什么是符号链接 + Data 真实树**：根盘 immutable 决定了 dpkg 状态必须外置；
  Data 卷是唯一已证可写且持久的卷。版本化目录 + `current` 链接使工具链升级
  等于「stage 新 payload → prep 同步到新版本目录 → 翻转链接」，旧版本保留可回滚。
- **为什么不学 Procursus 放 preboot**：本机无此卷（见 §1）。
- **包架构标识**：`iphoneos-arm64`（与 rootless 生态一致），包内路径前缀
  `/var/storm`。Sileo 的源配置、dpkg admindir 等全部按公开路径写。

### 2.1 待上机判别项（阻塞布局最终定版）

1. **Data 卷路径能否执行二进制**：本项目尚无任何工具从 Data 路径 exec 的记录。
   判别：已授权会话里把 `plj110-jbctl` 复制到
   `/private/var/mobile/Library/PLJ110Storm/probe/` 后直接执行，看退出码与日志。
   - 成功 → 按 §2 布局定版。
   - 失败 → 转 Plan B：`/private/var/storm` 改指根盘 payload（只读执行），
     dpkg/apt 的可变状态经配置重定向到 Data：
     `dpkg --admindir=/var/storm-state/admindir`、apt 的
     `Dir::State`/`Dir::Cache`/`Dir::Log` 指向 `/var/storm-state/...`
     （`/var/storm-state` 为 Data 上的真实目录，由 staged 符号链接暴露）。
     Plan B 下装包写 `.app` 到 Data 的 Applications 目录仍需 exec 判别通过，
     否则包内应用不可运行——该结论同样由判别 1 给出。
2. **根盘运行系统上 `/private/var` 是否可写**：不假设可写。`/private/var/storm`
   符号链接作为 staged payload 的条目落盘（payload 根树含 `private/var/storm`
   链接条目），不依赖运行时创建。
3. **root 卷上 setuid 位是否生效**（阶段 4 helper 的前置）：判别方法见
   `rootexec/README` 对应节；不生效则 helper 改走内核协助形态，接口不变。

## 3. 组成与阶段

| 阶段 | 内容 | 本轮产物 |
| --- | --- | --- |
| 0 | 本规格：前缀、布局、包架构、判别项 | 本文件 |
| 1 | 最小工具链子集（dpkg、apt、dash、核心文件工具、uicache）按 storm 前缀组装成 bootstrap 文件集 + manifest | `build.py`、`sources.json`、`bootstrap/` 输出 |
| 2 | payload 化（可 stage 的 root 树）+ 开机/首次 prep 脚本 + `plj110-jbctl --status` 探针更新到 storm 路径 | `prep/`、`plj110/appsync/jbctl.m` 修改 |
| 3 | 受控 root 执行通道（窄接口 helper）+ SileoRootWrapper 对接形态 | `rootexec/` |
| 4 | Sileo 本体构建/重打包（iphoneos-arm64、storm 前缀适配） | `sileo-pkg/` 或卡点记录 |

uicache 的取舍：优先 Procursus uikittools 的 `uicache`（通用：任意 bundle id、
前缀下 `Applications/` 注册）。`plj110-jbctl --register` 只处理根目录
`/Applications/<Name>.app` 且 bundle id 限定 `org.plj110.*`，只能注册 PLJ110 自有应用，
不能替代通用 uicache；两者并存，jbctl 作为 PLJ110 自有应用的既有通道不动。

## 4. 与现有 `/private/var/plj110/jailbreak/20H392/` 的关系：并存

- AppSync runtime、内核哈希合同、PLJ110Installer 都绑定旧前缀，迁移会同时动
  内核合同与已构建 runtime，收益为零、风险实在——不收编。
- storm 的 payload 放在同级新目录 `/private/var/plj110/storm/`，状态放在 Data 的
  `/private/var/mobile/Library/PLJ110Storm/`；`plj110-jbctl --status` 同时报告两套。
- 长期若 storm 成为唯一包管理面，再单独决策 AppSync runtime 的去留。

## 5. 验收口径

- 每阶段产物必须有主机侧校验（架构、签名状态、manifest 哈希、脚本语法、
  白名单测试），校验脚本随产物提交。
- 「装上 Sileo」的验收不在本轮：需上机完成 §2.1 判别、payload staging、
  prep、helper 激活、Sileo 图标注册与启动、真实源 `apt-get update` 与
  小包安装全链，缺一环只能报到该环为止。

## Build status (2026-11-27, host-verified)

`build.py` (pinned sources in `sources.json`, SHA256-verified, cache under
`.local/plj110/sileo-cache`) cross-compiles for arm64-apple-ios16.0, prefix
`/var/storm`, and `verify.py` gates the result. Current output
(`plj110/out/storm-bootstrap-20261127`, one clean end-to-end `build.py` run):
**154 files, 15 Mach-O, verify 0 problems**. (An earlier incremental run
reported 332 files; that tree had accumulated two dpkg prefix layouts in
one sysroot and the count was wrong. The cleanroom and final runs agree
at 154, including dpkg's 85 perl modules under `usr/share/perl5` after
pinning `--with-perllibdir`.) — every Mach-O arm64 + iOS platform + ad-hoc signed, dpkg's
compiled-in admindir is `/var/storm/Library/dpkg`, dpkg links the storm
`liblzma.5`/`libmd.0`, and no file references `/var/jb`.

Built: libmd 1.1.0, liblzma 5.4.4 (xz, library only), dash 0.5.12 (as
`usr/bin/sh`), GNU patch 2.7.6 (`usr/bin/patch` + `gpatch`), dpkg 1.22.6
(Procursus `build_patch/dpkg` + `dpkg-ios` applied; `--disable-nls
--disable-dselect --disable-start-stop-daemon --without-libselinux
--without-libzstd --without-libbz2`), uicache (uikittools-ng 2.1.8).

Not built, deliberately not faked: **apt** (pinned 2.9.4; needs xxhash,
liblz4, zstd and the GnuTLS tree cross-built first) and **coreutils**
(pinned 9.5, optional). Until apt lands, installs are local
`dpkg -i file.deb` only.

Build notes / deviations, all deliberate:
- dash uses the Debian orig tarball (ships generated `configure`); the
  kernel.org snapshot has none and the build Mac has no autotools. An
  earlier pin of a nonexistent `.orig.tar.xz` pool path briefly recorded
  the SHA256 of a 404 page; corrected via snapshot's file API and the
  tarball magic is now sanity-checked by extraction.
- dpkg's configure hard-requires GNU patch (`DPKG_PROG_PATCH`) and bakes
  the found name in; a host GNU patch satisfies configure and the cross
  build ships `usr/bin/{patch,gpatch}` so the name resolves on device.
- The iOS SDK marks `system()` unavailable. GNU patch and dpkg each have
  exactly one call site (ed-script runner; dpkg's pre/post-invoke hooks);
  both are replaced at build time with an equivalent fork/exec of
  `/var/storm/usr/bin/sh` (asserted single occurrence in `build.py`).
- uicache needs two ObjC classes from the private MobileContainerManager
  framework; the public SDK has no stub and the 20H392 DSC binary is not
  ld-consumable, so `build.py` emits a minimal two-class `.tbd`.
  uicache's `APP_PATH` default (`/var/jb/Applications`, behind `#ifndef`)
  is overridden to `/var/storm/Applications`.
- Host-tool compiles go through an SDK-26.5 shim (the non-login CLT 27.2
  SDK breaks host linking; same workaround as the baseband host tests).

## Payload & prep (stage 2, host-verified)

`payload.py` turns a bootstrap build into a stageable rootfs overlay
(`plj110/out/storm-payload-0.1.0`, 335 entries, `payload-manifest.json`):
`private/var/plj110/storm/payload/0.1.0/` (the immutable tree),
`private/var/plj110/storm/prep.sh`, and the `private/var/storm` symlink.
Baking the overlay into a root image / install list remains a separate
owner-authorized step; nothing was staged.

`prep.sh` (POSIX, `sh -n` clean) runs as root on device — normally via
`plj110-jbctl --storm-prep`, which spawns it with the payload's own shell —
copies the payload to `PLJ110Storm/<version>` on Data, initializes the dpkg
admindir skeleton there, and atomically flips `PLJ110Storm/current`.
`plj110-jbctl --status` now probes the storm paths and prints both symlink
targets; jbctl compiles clean for arm64/iOS 16.


## Root execution (stage 3, host-verified)

`rootexec/` implements the controlled root channel:

- `plj110-rootexec` (the chain's only setuid binary, mode 4755) authorizes in
  order: effective uid 0; parent process is a pinned caller (path +
  SHA256, `caller_check.h` — the userland echo of the kernel's exec-time
  hash verification, with the same TOCTOU caveat class as AppSync's
  repair-style verifier); the request passes `rootexec_policy.h`. It
  then execve's a fixed absolute binary with a scrubbed environment. No
  shell anywhere. Audit lines go to stderr and
  `/private/var/mobile/Library/PLJ110Storm/rootexec.log`.
- Policy verbs: `dpkg`, `dpkg-deb`, `apt-get`, `uicache`. Deny lists
  block prefix escapes (`--root/--admindir/--instdir/-o/-c/--preinvoke/
  --postinvoke/--force-all`...); uicache paths are confined to
  `/var/storm/Applications/` and `/Applications/`. Host unit tests:
  **21/21 passed** (`rootexec/build.py` runs them on every build).
- `giveMeRoot` is the Sileo-facing shim, shaped by the real contract
  (next section): argv = {"giveMeRoot", <tool path>, args...}. It is an
  unprivileged translator to rootexec verbs — after its execve, the
  parent of the rootexec process is still Sileo, so rootexec pins the
  Sileo app binary itself; a tampered giveMeRoot cannot exceed policy.
- The Sileo caller entry (`callers.json`) is deliberately unpinned
  (sha256 null = never authorizes) until the Sileo packaging step
  supplies the built app's real hash and as-installed path.
- Whether the setuid bit is effective on this root volume is
  discriminator 3; if it is not, the same interface is served by a
  kernel-assisted launcher later (the policy/caller code is unchanged).

## Sileo itself (stage 5, evaluation with evidence)

Facts from the official `org.coolstar.sileo_2.5.1_iphoneos-arm64.deb`
and the Sileo/Sileo 2.5.1 sources:

- The deb is a rootless package (`./var/jb/Applications/Sileo.app`, thin
  arm64, `Depends: coreutils, dpkg, apt, libzstd1`). Repacking it for
  storm is **not viable**: prefix detection markers and tool paths are
  compiled in, and its root path assumes jailbreak facilities.
- Root path: on iOS 13+, Sileo spawns tools **directly** with
  `posix_spawnattr_set_persona_np(99, OVERRIDE)` + persona uid/gid 0
  (APTWrapper.swift). `giveMeRoot` (bundled in the app) is only the
  pre-iOS-13 fallback. Whether this port's kernel honors persona-99
  override is unknown — **discriminator 5**. If it does not, a
  source-patched Sileo calls the giveMeRoot shim above instead.
- Prefix: everything derives from `CommandPath.prefix`
  (CommandPaths.swift), gated on `Bootstrap.procursus_rootless`; the
  dpkg architecture switch keys on the same value (DpkgWrapper.swift).
  Teaching the detection a storm case returning `/var/storm` is a small,
  centralized source change — the intended route.
- Build system: custom Makefile + Xcode project, codesign via **ldid**
  (already built by this project for AppSync), one submodule
  (Deps/DepictionKit, reachable via the proxy), swiftc present on the
  build Mac. A source build is therefore feasible as a follow-up round;
  it was not attempted here because (a) its `Depends` (apt, coreutils,
  libzstd1) are not yet in the bootstrap — apt is the long pole — and
  (b) the persona-99 question decides the spawn patch shape. Producing
  an .app before those land would be a hollow artifact.

## Round 2 (2026-11-27, host-verified): apt tree, payload 0.2.0, Sileo trial

The apt dependency tree and both remaining Sileo `Depends` are built.
One clean end-to-end `build.py` run (`plj110/out/storm-bootstrap-r2-20261127`)
plus `verify.py`: **411 files, 196 Mach-O, 0 problems** — including the
load-closure check (every dylib a Mach-O loads is a system library or
present under its `/var/storm` install name), the 00storm status pin,
and the Sileo dependency set. Payload regenerated as **0.2.0**
(`plj110/out/storm-payload-0.2.0`, 414 entries); `prep.sh` now also creates
the apt state/cache skeleton idempotently. Nothing staged to a device.

Built this round (all arm64, prefix `/var/storm`, install names
verified): xxhash 0.8.2, lz4 1.9.4, zstd 1.5.5, gmp 6.3.0, nettle 3.9.1
(+hogweed), libtasn1 4.19.0, libgpg-error 1.48, libgcrypt 1.10.3,
berkeleydb 18.1.40 (C library only, headers in `include/db181`),
gnutls 3.8.5 (lean config: no p11-kit/idn2/brotli, included unistring),
**apt 2.9.4** (full tool set + libapt-pkg 6.0 + methods in
`usr/libexec/apt/methods`, matching libapt-pkg's compiled-in paths),
**coreutils 9.5**. apt's compiled-in `Dir::State::status` problem is
handled by the shipped `00storm` pin (see `build.py assemble()`).

Round-2 build fixes, all in `build.py` with the evidence in comments:
- lz4: Procursus's `ln -s` → `$(LN_S)` rewrite broke the tarball's own
  `LN_SF = ln -sf` definition (LN_S is undefined here), so `make
  install` tried to execute a program named `f`. Rewrite dropped.
- libgcrypt: iPhoneOS SDK headers omit the `getentropy()` declaration;
  added at the single use site in rndgetentropy.c.
- xxhash: PREFIX must be passed at build time too, or the dylib
  install name stays `/usr/local/lib`.
- berkeleydb: Procursus's nodoc.diff is load-bearing, not cosmetic —
  with sql/stl off, `install_docs` copies doc dirs that are never
  produced and `make install` fails. Its one-line change is applied
  to `dist/Makefile.in`.
- gnutls: nettle & friends are found via pkg-config; the cross
  pkg-config wrapper (factored out of `build_apt`) goes first in PATH.
  3.8.5 dropped `--disable-guile`/`--enable-local-libopts`; removed.
- apt: host `triehash` is a hard CMake requirement — pinned 0.3 in
  `sources.json`, installed into the host shim dir by `build_apt`.
  USE_NLS=0 i18n stubs clash with the SDK's `<locale.h>` (dropped
  `throw()`); `<libproc.h>`/proc_pidinfo guarded to non-iOS Apple so
  ExecFork uses its generic FD_CLOEXEC fallback; `system()` call
  sites in cdromutl/fileutl/private-source routed through a
  fork/exec of the storm shell (same replacement as dpkg/patch).
- coreutils: `ac_cv_func_clock_settime=no` — the SDK marks
  clock_settime unavailable; gnulib's settime() then uses the
  settimeofday fallback.

### Sileo trial build (2.5.1 sources + storm patch)

`sileo-storm-prefix.patch` (this directory) is the reproducible
prefix patch: a `/var/storm/.plj110_storm_strapped` marker (shipped by
`assemble()` at the tree root) flips `Bootstrap.plj110_storm`, which
makes `CommandPath.prefix` return `/var/storm`, points the six
coreutils tool paths and `CommandPath.sh` (`usr/bin/sh`; storm has
no `bin/sh`) at the prefix, and makes DpkgWrapper treat the prefix
as rootless. Verified: `patch -p1` on pristine 2.5.1 sources
reproduces the patched tree exactly.

Trial build outcome — **no .app/.deb produced; blockers pinned**:
1. giveMeRoot builds and signs, but only after building a host
   **ldid** (2.1.5-procursus7) and host **libplist** 2.3.0 from the
   AppSync signer cache tarballs — neither existed on this Mac.
   (Host C++ recipe that works: CLT clang++ with `-std=c++20` and
   its own MacOSX.sdk; the Xcode-15/older pairings fail inside
   libc++ headers.)
2. **xcodebuild aborts deterministically before compiling**:
   Xcode 15.0.1 (the only Xcode on the Mac) hits a DVTAssertions
   failure in IDEContainerQuery during input-option resolution,
   with duplicate DVTDownloads class registrations from the host's
   newer /Library/Developer frameworks. Reproduced with a scrubbed
   environment; not a Sileo-source problem.
3. **Deps/DepictionKit is empty** in the source copy (submodule
   never fetched) and the Mac's GitHub proxy (127.0.0.1:7890) was
   down during this round, so neither the submodule nor a fresh
   2.5.1 tarball could be fetched. The app target needs it.

Spawn path, recorded for the persona discriminator: on iOS 13+,
APTWrapper and RootWrapper spawn tools **directly** with
`posix_spawnattr_set_persona_np(99, POSIX_SPAWN_PERSONA_FLAGS_OVERRIDE)`
+ persona uid/gid 0; `giveMeRoot` is only the pre-iOS-13 fallback
(and RootWrapper's explicit spawnRoot helper). So a stock 2.5.1
Sileo on iOS 16 never exercises giveMeRoot: if the PLJ110 kernel does
not honor persona-99, the follow-up patch must force the
giveMeRoot branch when `Bootstrap.plj110_storm` is set, landing on
this round's rootexec chain. Deciding input = discriminator 5
(on-device), unchanged.

## iOS 27 内置 (24A446, 2026-12-18)

Built-in shape follows the proven AppSync iOS 27 overlay
(`plj110/out/appsync-ios27-24A446-arm64e/root/`: `private/var/plj110/jailbreak/24A446/`
+ `Applications/PLJ110Installer.app`, all arm64e, minos 16.0, staged via the
root-manifest flow). Storm rides the same overlay, no new channel:

1. Bootstrap: `build.py --arch arm64e --build-id 24A446 --out
   plj110/out/storm-bootstrap-24A446-arm64e`, then `verify.py` (now also checks
   arm64e subtype when the manifest target says arm64e), then
   `payload.py --version 0.3.0-24A446` -> overlay
   `private/var/plj110/storm/payload/<ver>/` + `prep.sh` +
   `private/var/storm` symlink, merged into the same root overlay as
   AppSync before root-manifest staging. Baking/staging/flashing remains
   owner-authorized; nothing here touches a device.
2. Root channel: `rootexec/build.py --arch arm64e` (host policy tests
   21/21, arm64e Mach-O verified 2026-12-18). `plj110-rootexec` installs
   mode 4755; Sileo caller stays unpinned (fail-closed) until Sileo.app
   exists.
3. Sileo.app itself is still NOT produced: Xcode is still 15.0.1
   (xcodebuild DVTAssertions abort, stage-5 blocker 2) and
   Deps/DepictionKit is still unfetched. Built-in today = bootstrap +
   rootexec + payload; do not claim a Sileo icon.
4. On-device discriminators unchanged and still open: Data-volume exec
   (2.1.1), setuid effectiveness (2.1.3), persona-99 override (stage 5).
   First boot with the overlay: run prep, `plj110-jbctl --status`, then
   `dpkg --version` / local `.deb` install before any remote source.
