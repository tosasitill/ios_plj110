# ios_plj110 · 在 PLJ110 上运行 iOS 27

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

面向 **PLJ110（天玑 MT6993）** 的系统移植实验。当前方向（2026-12-07 拍板）：
**iOS 27（24A446）+ NativeMetal V2 直达架构**——着色器经 AIR → NIR → IR3 → PM4 直达 Mali，
零 metal2vulkan / Vulkan。设备身份 D93（iPhone17,1），画布 1254×2760 原生像素 1:1 整数放大，
不等比拉伸。旧 iOS 16 / metal2vulkan 线仅作历史参考保留，不再是主线。

**真机能开机进桌面，但不适合日常使用。** 多个子系统仍未通（见下表）。实验环境的安全保证
不同于原厂系统，请勿存放个人数据。仓库不提供可直接安装的系统镜像。

## 最新实测 · 2026-12-18 r2156

证据：统一日志约 89 秒开机窗（20:28:38–20:30:07）+ USB 日志。以下严格分三级：
**真机成立**（本轮日志直接证明）/ **落码未验**（代码已进树或主机测试过，真机未验收）/
**未通**（本轮明确失败或阻塞）。窗口没覆盖的写「未覆盖」，不推断。

### 真机成立

- 开机无 panic；GPU enqueued/completed **3286/3286**，DISPLAY MODE active=1。
  活跃窗 presented 约 38.8 fps、dropped 9、gpu_defer 46——流畅度仍未达标，不宣称 120 Hz 实显。
- 触摸恢复：连续 reports，reports=80、err=0（r2136 曾失效）。
- 蓝牙 vendor27 桥 `type0-installed` 多次成立（路径不匹配根因已修）；但 bluetoothd 多次重启、
  file_errno=13，**配对 / A2DP / HFP 未验收**。
- 内核 AWDL 已跑：第二 BSS 被固件接受（bcWidx=2）、ROC 256/256 granted、PSF/MIF 已 queued、
  awdl0 已创建。这是内核层成立，不等于 AirDrop 可用（见未通）。
- 灵动岛 `drawn black` 已出现、force-split=1；但 provider 仍是 Fallback，几何未验收。

### 未通 / 阻塞

- **AirDrop**：wifip2pd 仍 Sandbox 失败循环（8 个 pid），wifid 报 AWDL not supported，
  CoreWiFi 不认 awdl0。这是当前第一阻塞；同账号发现与传输均未做。
- **Apple ID / APNs**：akd 的 ADI provisioning 反复失败（-43004），BAA 卡在 reference key，
  ctkd selector 43 仍 Unsupported。APNs 身份（p12）已 staging 进构建，但 loopback Anisette
  是否被 akd 实际使用**未证明**。无 SEP、无出厂 attestation，Apple 账号登录与 APNs
  **不能写成可用**，也不伪造 attestation。
- **NFC**：SN220T 引脚/时钟正常，CORE_RESET 写失败（errno=6），未通。目标仅 CoreNFC 读卡，
  不做 Apple Pay / eSE。
- **Safari**：本轮未启动，未覆盖（桥 hook 两处修复已落码，待真机验收 scene ready / WebContent 拉起）。
- **相机预览、振动/音频、短信/IMS**：均未真机验收。相机 tile-kernel imageblock 的
  RT seed/writeback 仍缺；短信/IMS 的 park 修复已落码，qualified 仍待证明。
- **HEVC/HEIF 硬解**：ready=0，缺 MM-SMMU authority。不用 stub 伪造授权。
- **IPA 安装**：安装器已写入 /Applications，但桌面注册、Finder 配对、AppSync 签名绕过的
  真实安装均未验收；内置 Sileo 本体未产出（构建工具链崩溃）。
- Wi-Fi 能扫描，未手动关联验收；GPS 仍报 HIF layout pending；睡眠只有熄屏、无 SoC suspend。

### 落码未验（主机测试过 ≠ 修好）

Action Button（左侧 Snap Key 映射，GPIO14）、UFS bounce 扩 2 MiB、DDR 负载投票、
调度 v3、天气小组件冷启动修复、PVRTC1、相机 imageblock ObjC 层等均已落码并过主机测试，
真机验收前不宣称修复。

## 构建须知

- **在主树直接改，不新建 worktree、不新建分支**（2026-12-17 约定），只有明确要求并行隔离时才建。
- **只刷 `boot_b`**。不改 slot A、bootloader、GPT、modem、persist，不 set_active。
  刷机/重启前核对镜像身份与当前槽位，不盲刷。
- **patch 镜像教训**：被 patch 携带的文件（如 `plj110_amfi.c` 经 `0004-plj110.patch`）
  改源码必须同步改 patch，否则修复不进镜像、prepare 还会失败。构建前在 prepared tree /
  候选清单里查修复标记，不只看工作区 diff。
- **蓝牙候选污染**：`plj110/kernel/generated/plj110_bt_root.inc` 若存在会污染普通内核构建，
  普通构建前检查并移走。
- **boot 配置**：内核变体构建必须用 radio boot-device 配置；默认 `plj110/build/boot.json`
  会静默丢掉 radio 配置（modem、双卡、相机、Wi-Fi）。
- **Mac 环境**：构建在 Mac 上做。非登录 shell 的裸 `python3` 是系统 3.9 且缺 lz4，
  用 `/opt/homebrew/opt/python@3.15/bin/python3.15`（或框架版 python3.13）；
  PATH 需含 LLVM；主机单测需 SDK shim（`c++` 指向 MacOSX26.5.sdk），
  否则默认 CLT SDK 链接报错是环境问题、不是回归。
- **日志提取**：手机切 Android + adb 授权后，Mac 上跑
  `.local/plj110/tools/extract_unified_logs.py --list` 列时间戳、`--since <UTC>` 只读拉取并解码。
- **密钥红线**：APNs p12 及任何含私钥的生成文件/镜像绝不提交、绝不外传；
  含私钥的生成头必须保持 gitignored。
- **命名**：全面 PLJ110 命名重写进行中，规范见 [NAMING.md](NAMING.md)；B1 文档已先行，
  代码/目录按 B2–B13 分批迁移。不要在批次外擅自批量改名（boot 参数、日志前缀、
  patch 文件名改名会断兼容，须生产者/消费者同批）。

构建入口与命令见 [plj110/build/PLJ110.md](plj110/build/PLJ110.md)；长期规则见 [AGENTS.md](AGENTS.md)；
当前状态与下一步见 [NOTES.md](NOTES.md)（与本页冲突时以更新日期更近者为准，并回头修正旧页）。

## 源码与来源

| 路径 | 内容 |
| --- | --- |
| [plj110](plj110) | iOS 27 构建与真机测试入口，见 [plj110/build/PLJ110.md](plj110/build/PLJ110.md) |
| [plj110/](plj110/README.md) | 全部移植代码：[内核 overlay](plj110/kernel/README.md)、[XNU 补丁](plj110/xnu/README.md)、[图形](plj110/metal/NativeV2/README.md)、[基带](plj110/baseband/README.md)、[相机](plj110/camera/README.md)、[媒体](plj110/hevc/)、[工具](plj110/tools/) |
| [docs/](docs/README.md) | 按主题归档的研究与设计（多为带日期的历史记录，不是当前状态） |
| [NOTES.md](NOTES.md) | 当前交接：状态、固定输入、下一步 |
| [AGENTS.md](AGENTS.md) | 工作约定与设备安全规则 |

仓库以 [MIT 许可证](LICENSE) 发布。参考来源包括 UniXNU、hackios-xnu-kernel、dali、
OPPO MT6993 源码及本地静态分析；第三方材料遵循各自许可。请勿提交 Apple 二进制、
IPSW 内容、设备转储、设备标识符、原始日志或任何私钥材料。
