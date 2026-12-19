# PLJ110 AppSync / 越狱用户态接入

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156：** iOS 27 侧安装器已写入 /Applications，但桌面注册、Finder 配对、AppSync 签名绕过的真实 IPA 安装均未真机验收。下文 iOS 16 记录不构成 iOS 27 证据。

> **iOS 16.7.16（20H392，D22）旧线（2026-12-15 标注）：** 本页描述的 runtime、路径与运行记录都属于
> iOS 16 / HFSX 根这条旧线；当前目标 iOS 27（24A446，D93）的状态见 [`../../NOTES.md`](../../NOTES.md)，
> 本页没有 iOS 27 的验收记录。kernel 侧的 `plj110_appsync*`、`plj110_installer_app`、`plj110_local_storage`
> 钩子仍在 `plj110/xnu/ios27/0004-plj110.patch` 中。iOS 16 线的逐轮记录见旧 NOTES（`git show 27ab81a0:NOTES.md`）。

这是 **20H392、arm64 的离线候选**，不是已验收的完整越狱或 Mac 配对镜像。
iOS 16 线最后的私有 runtime 为 **v6**，包含 storage repair 工具与注入/storage 链；历史 `~/428.txt`
有 v6 注入/storage repair 运行证据，但没有 Mac 传输后的真实 IPA 安装、应用启动或持久性验收。
kernel 只验证并注入精确 runtime 环境，不安装这些文件。`.local/` 的 v6 路径与候选 manifest
是私有构建输入，不提交到 Git。
不改 Apple executable、launchd plist、dyld cache，也不移植 sheng 的
arm64e/PAC、SPTM、trust-cache-v2、DWC3 或全局 vtable 补丁。

## 已接入的路径

- `vendor/AppSync.m`：installd 和 MobileInstallationHelperService 的
  `MICodeSigningVerifier performValidationWithError:`；SpringBoard 的
  `FBSSignatureValidationService trustStateForApplication:`。
  核对 Objective-C 返回值和每个参数/属性的 type encoding 后才换 IMP；
  不兼容时明确保持原实现。仅影响 Data 上 `.app`，原始 verifier 的选项在
  `@finally` 中恢复。20H392 的本地 framework 中已找到这些 selector 字符串；
  字符串不是 runtime ABI 或 hook 成功证明。
- `vendor/Signing.m` 和 in-process ldid：原校验先执行；失败时才锁定安装副本、
  拒绝加密/畸形 code 和逃逸 symlink，递归生成 ad-hoc 签名并重新走原校验。
  原样保留 entitlements。代码页和资源签名校验没有被这次改动关闭。
- `kern_exec.c`：显式 `appsync=1` 时，Data 用户 `.app` 的主程序不再被
  PLJ110 的系统兼容代码一律升成 platform。系统服务仍沿用原规则；不修改
  当前 AMFI/Sandbox 策略。避免把 sheng 的工程 trust cache 方案叠到现有策略上。
- exec 环境只注入三个目标 executable；两个运行库必须与构建 manifest
  的大小/SHA256 完全一致。不存在、改变或已有 DYLD 注入链时不追加。
  这些注入库由 Data 卷提供。全 APFS 的内嵌安装器单独发布，见下节。
- `plj110-appinst` 使用原生 LSApplicationWorkspace，先复制 IPA，避免原安装器
  消耗调用者原件。`plj110-jbctl --status` 只报告 AMFI 和工具文件是否存在，
  不伪造越狱成功、hook 加载、USB/Trust 或 root 权限。

## PLJ110 安装器（全 APFS 根）

477 启动时 PID 1 将签名包写入 `/Applications/PLJ110Installer.app`，SpringBoard
随后通过 `plj110-jbctl` 注册。使用 474 的 UUIDText/DSC 解码 477 统一日志后，
两次本地 IPA 请求均在 `MIClientConnection _installURL:…` 第 498 行因缺少
`CFBundleIdentifier` 返回 `MIInstallerErrorDomain(25)`。另一个下载事务的
`StreamingUnzipService` 写入报 `NSPOSIXErrorDomain(14)`，走独立的流式解包链。

安装器从临时 IPA 副本的 `Payload/<App>.app/Info.plist` 读取唯一主应用的
`CFBundleIdentifier`，随后连同 `ApplicationType=User` 提交给
`LSApplicationWorkspace`。它只读取该 plist，系统继续负责解包和安装。

`plj110/build/scripts/gen-installer-app.py` 将签名 App 生成内核内嵌表。全 APFS 根
启动时，`plj110_installer_app=1`（默认）在 PID 1 写入窗口校验现有文件。需要更新时，
先在 `/Applications/.plj110-installer-<摘要>` 写齐并校验新包，再交换整个目录。
上一版保留在该隐藏目录。既有设备上需确认 `PLJ110 INSTALLER APP: … errno=0`，
然后重试同一 IPA，检查 installd 完成安装并验证应用可启动。

## 本地存储（文件 App「我的 iPhone」/ Safari 下载）

症状同根：LocalStorage 文件提供者的默认域根目录是 AppGroup 容器
`group.com.apple.FileProvider.LocalStorage` 内的 `File Provider Storage`
（Safari 默认下载目录为其下 `Downloads`）。种子根盘里该容器只有元数据、
没有这个文件夹，stock 流程在本机不生成它；MobileSafari 的 LS 记录同时缺
dataContainerURL（容器在盘上存在）。v5/v6 的 jbctl 修复
（`--repair-container`、`--ensure-local-storage`）经 AppSync 从 SpringBoard
派生，在 r286/r287 日志中均 exit=0，但 fileproviderd 在开机约 13 s 已启动、
修复约 18 s 才落地，且修复从未校验 FP 域是否真被提供——用户侧症状依旧。

2026-11-27 起内核在 PID1（launchd 之前）做同一修复
`plj110_prepare_local_storage`（`kern_exec.c`，门控 `plj110_local_storage`，
默认开、`=0` 关闭，失败不阻塞启动）：按与 jbctl 相同的规则扫描 AppGroup
元数据标识定位容器，预建 `File Provider Storage` 与 `Downloads`（0755）
并把属主规范为 mobile（501:501）。jbctl 保留为二次修复，并新增只读的
FP 域普查日志（`fp domains count=… localStorage=… userEnabled=…`），供下轮
上机判定域是否被 fileproviderd 提供。主机测试
`plj110/tools/test_plj110_local_storage_bootstrap.py` 从真实 kern_exec.c 提取函数
验证发现/建夹/属主/门控行为。仍待上机验证：文件 App 是否出现「我的
iPhone」、Safari 是否能下载、FP 普查日志的实际值。

## 构建（只在 Mac）

```sh
python3 -I plj110/appsync/build.py --out plj110/out/appsync-runtime-<unique-name>
```

输出目录必须是新的 `plj110/out/` 子目录；不在 `.local/` 新建实验目录。生成：

- `root/private/var/plj110/jailbreak/20H392/{lib,bin,licenses}`；
- `runtime.json`：签名后的库/工具 metadata；
- `signer.json`：固定源依赖、target、cache 和 LGPL 可重链接对象的位置。

首次下载 ldid/OpenSSL/libplist，核对 pinned archive SHA256；后续命中
content-addressed cache。用系统 CA 校验 HTTPS，不关闭证书验证。
AppSync 是独立 GPL-3.0-or-later 用户库，归属见 `vendor/PROVENANCE.md`。
签名器依赖许可一起交付，不把它们改成仓库 MIT 许可。

正常内核构建使用私有 local config 的：

```json
{"appsync_runtime": "plj110/out/appsync-runtime-<unique-name>/runtime.json"}
```

`build.py` 只生成 gitignored `plj110_appsync_runtime.inc` **哈希 metadata**。
没有 manifest 的 `appsync=1` kernel build 拒绝，不暗中打包成功。
默认不开启；iOS 16 配置当时的 boot-args 为 603B，不要直接追加参数，当时的 607B 限制仍按此处理。

## 部署和验收门槛

1. **先确认新增根盘文件的 staging，再操作设备。** 只能按现有 pinned root
   manifest 的专用 extent 流程、preflight、备份和回读执行；本目录没有绕过
   consent 的自动部署器。不要普通文件写入 Android 上 pinned HFS 容器，
   不挂载/覆盖 live root 或旧快照，不修改 GPT/boot/modem/persist。
2. 仅库文件就位还不算成功：必须看见 `PLJ110 APPSYNC: verified runtime environment
   appended`，随后真实 installd/Helper/SpringBoard 的 adapter active 日志。
   ABI mismatch 或 loader error 时返回该层，不虚报“可以安装”。
3. 只有 runtime 已 staging 且注入链确认活跃后，才在设备 iOS 的已授权控制会话执行：

   ```sh
   /private/var/plj110/jailbreak/20H392/bin/plj110-jbctl --status
   /private/var/plj110/jailbreak/20H392/bin/plj110-appinst /path/to/Example.ipa
   ```

4. Mac 的真实配对和安装入口见 `../usb/README.md`；先接通原生 Apple USB，
   再验收 Trust/Pair/TLS、AFC/Install/Lookup、应用实际启动、重启后的持久性。
   仅 Install Complete 或 appinst exit0 不代替这组验收。

## 越狱环境边界

当前 PLJ110 已有非强制 AMFI/Sandbox 和 root/system compatibility，但这不是
完整 bootstrap。这次 runtime **不包含** dpkg/APT、Sileo/Cydia、通用 tweak
注入器或 OpenSSH，也不设置默认 root 密码、不启动监听服务。不能因此声称
“完整越狱环境已经安装”。下一步需要选择兼容 iOS16/D22 的 bootstrap，
核对 source、依赖和原文件冲突，并在单独确认后 staging。不要直接执行
palera1n 的 loader/postinst：它的 APFS、mount、launchd 和 kernel 假设不适用本机
HFSX/MT6993。Finder/原生 USB backend 仍是独立未完成项。
