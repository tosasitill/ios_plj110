# PLJ110 iOS 27 PAC 离线审计

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

2026-12-11，基于 `fb2d26a5`。范围为 [iOS 27 移植计划](migration-plan.md)阶段 0。本轮证据来自项目源码、已有设备日志、原厂源码快照及主机编译实验。

## PLJ110 与 sheng 的差异

| 项目 | PLJ110 证据与迁移判断 |
| --- | --- |
| 引导核 | 既有 560 日志的 `boot EL=1` 表明该次 LK 已在 EL1 交接。[`shim/start.S`](../../plj110/shim/start.S) 的 EL2 路径将 HCR_EL2 写成 RW 单位掩码，API/APK 为零。这个源码差异仅在实际经过 EL2 时适用。EL1 路径继承固件现状，优先测可访问性。 |
| 次核与恢复 | [`PLJ110CPU.cpp`](../../plj110/kernel/src/iokit/Kernel/arm/PLJ110CPU.cpp) 通过 PSCI SMC 的 CPU_ON 进入 `plj110_secondary_entry`，powerdown CPU_SUSPEND 也使用该入口。其次核 EL2 分支同样以 RW 单位掩码写 HCR_EL2。560 记录 8 核通过 SGI1，缺逐核 PAC/入口 EL 证据。把冷启动次核与从 powerdown 重入分别验证。 |
| 页表 | [shim](../../plj110/shim/mmu.c) 用 4 KiB、39 位 VA 临时身份映射，`xnu_enter` 关闭 MMU 后进内核。8796 的内核页和 [payload](../../plj110/tools/base/mkpayload.py) 用 16 KiB，并按 32 MiB L2 block 推导 `virt_base`。Sheng 的 4 KiB 补丁涉及 bootstrap、用户 ABI、代码签名缓存、shared region 与 block split。PLJ110 保留 16 KiB 内核页，分别检查 12377 pmap、VA/PA、TCR、签名粒度及 shared cache 映射。 |
| PAC 密钥与异常 | UniXNU `native-pac-keys.patch` 在早期启动装载五组架构密钥，初始值由计数器经 SplitMix64 派生，所有进程共用一套。 `native-pac-arm64-user-jop.patch` 调整异常入口和 EL0 返回的启用位。可参考初始化顺序和调用点。正式 PLJ110 配置需另行落实密钥随机性、发布时序、跨进程隔离与恢复。 |
| 整包兼容性 | [PLJ110 packer](../../plj110/tools/mkpayload.py) 只收 plain arm64 并要求 `LC_UNIXTHREAD`。[底层 packer](../../plj110/tools/base/mkpayload.py) 把支持格式的链重定位展开成普通地址。arm64e 配置需有独立的接受条件，保持 authenticated fixup 元数据由 XNU 在设备上处理。先验证 standalone 12377 格式，fileset 及 24A446 kext 随后接入。 |

对应上游源码为 UniXNU `7b1237932be1c66c85b39ddb702e1473deb1cc3b`。 [架构补丁顺序](https://github.com/UniXNU/UniXNU/blob/7b1237932be1c66c85b39ddb702e1473deb1cc3b/profiles/arch/arm64e/patches/xnu/series) · [PAC 实现说明](https://unixnu.com/porting/arm64e)

## 源和工具链

- 上游 iPadOS 27 profile 固定 XNU `xnu-12377.121.6`（`ac9718fb1af618d5ce8678d0dc6e8a58f252216f`），使用该版 DriverKit、`xnu-8796.101.5` TrustCache 头及 profile 内的 libpthread、libplatform、libdispatch、AvailabilityVersions 等版本。XnuPrelink 参考提交为 `34c80648e10bb08c13c44502e165fab37342049f`。本地已有 XnuPrelink 快照的来源版本尚未确认。 [iPadOS 27 profile](https://github.com/UniXNU/UniXNU/blob/7b1237932be1c66c85b39ddb702e1473deb1cc3b/profiles/os/ipados-27.0.1-24A446/profile.toml) · [XnuPrelink revision](https://github.com/UniXNU/XnuPrelink/tree/34c80648e10bb08c13c44502e165fab37342049f)
- 该 UniXNU 修订有 24A446 iPad profile。iPhone17,1 的 24A446 IPSW 由上游镜像清单确认，固定私有输入当时只有 20H392（现已有 `.local/apple/ios27-24A446/`，见 [NOTES.md](../../NOTES.md) 第 2.2 节）。待离线导入手机捐赠包后，从 BuildManifest 确定真实 board identity，记录 kernelcache 版本、UUID、哈希和 fixup 格式，另取 OS、Cryptex、DeviceTree、匹配 trust cache。iPad 与 iPhone 分别用各自的镜像版本和 fileset 映射。 [镜像清单](https://unixnu.com/guide/requirements)
- 主机 Xcode 15.0.1 提供 iOS 17 SDK。Xcode Clang 15.0.0 和 Homebrew Clang 22.1.8 都用 `-target arm64e-apple-ios27.0 -ffreestanding -c abi.c` 编出 520 B 的 arm64e 对象，含指向 `entry` 的 authenticated relocation（type 11）。测试源码为 `int entry(void); int (*volatile authenticated_entry)(void) = entry; int entry(void) { return 27; }`。
- 用同一 LLVM 22 对象链接。Homebrew `lld@22` 22.1.8 接 `-arch arm64e -platform_version ios 27.0 27.0 -e _entry -fixup_chains` 时 exit 1，拒绝 arm64e chained fixups 和该重定位。同参数下 Xcode 15 `ld` exit 0，49,432 B，含 `LC_DYLD_CHAINED_FIXUPS`。改用 Xcode 15 `ld -ld_classic -static -arch arm64e -platform_version ios 27.0 27.0 -e _entry -threaded_starts_section` 也 exit 0，32,872 B，含 `__thread_starts` 和 `LC_UNIXTHREAD`。首个独立 12377 内核候选优先验证 Apple classic 链接路径。此实验只覆盖最小对象和链接器，SDK/KPI、内核链重定位和启动仍待验证。

## 最小探针与判定

1. **先测引导核 EL1。** 在现有 plain-arm64 诊断路径增设可选探针，从 shim 完成 16 KiB 能力检查后读取 PAC ID 字段及实际 EL，记录引导 EL、MPIDR、能力字段及阶段。捕获探针内同步异常的 ESR 和指令位置，恢复仅限已知探针点。现有通用异常处理继续走原有逻辑。
2. **检查架构访问和指令。** 有能力声明才检查五个密钥寄存器组。先做读与同值写回，写后用屏障同步。对 PACIA/AUTIA 与 PACGA 分别验证有效输出和认证往返。检查签名变化以区别禁用时的等效空操作。若启用位需调整，限独立探针代码段，保存并恢复原状态。日志仅输出通过、禁用、陷阱和失败阶段，密钥及签名值留在本核。
3. **验证次核与 EL0。** 先在现有 XNU 次核完成基本初始化、SGI 可用后采样各核 EL1；再用受控 EL0 测试验证非特权指令。记录逐核实际结果，以及普通热上线和明确的 powerdown 路径。12377 端另外检查签名生成、上下文切换与恢复中的密钥连续性。
4. **判定。** 固件或 EL2 拦截优先定位在实际交接路径。能力位、编译结果、EL1 运行、EL0 运行及多核恢复分别作为证据。阶段 1 首个实现只加引导核诊断，得到授权和实机结果后扩到次核。

主机 `python3 -I plj110/build/prepare-local.py --check` exit 0，验证现有固定输入布局。未执行 XNU 全量构建或 CI，未生成 boot.img，也未连接或操作设备。

## PLJ110 首次 PAC 候选

`ios27-pac-el1-r3` 使用已经适配 PLJ110 的 8796 / 20H392 启动链。启动参数 `plj110pac=1` 在 PLJ110CPU 的正常初始化点逐核记录 EL1、MPIDR、MMFR0 和 PAC 能力位。能力满足时读写回相同的五组架构密钥，暂时开启 EnIA，验证两组 modifier 的 PACIA/AUTIA 往返，以及 PACGA 的同输入一致性和不同输入区分。结束时恢复 SCTLR 与 DAIF，日志只输出能力与结果。同步恢复限内核态、探针指令范围及相关异常类别。若更高异常级接管故障，最后一个 `PLJ110 PAC: begin` 只标记执行进度。

一次授权启动收集 `PLJ110 PAC: begin/end` 的八核配对和既有 SGI1 检查。结果 `0` 为测试通过，`1` 为地址或通用能力字段缺失，`2` 为签名无变化，`3` 为地址认证往返失败，`4` 为 PACGA 一致性失败，`0x101` 至 `0x103` 分别为密钥寄存器、地址 PAC、通用 PAC 阶段的探针内异常。只有 `boot=0` 的记录可用于恢复后判断。EL0、实际 powerdown 以及 24A446 继续作为后续验收项，首轮按 CPU 初始化及日志可用性结束。

## r3 实机结果与 r4

r3 刷写后启动一次，按用户要求复现时重启同一个镜像。用户从屏幕读到 `Console I/O from interrupt-disabled context`。第一次 USB 只收到 4,072 B 的 LK/shim 数据，第二次连接时收到 USB 请求错误，日志为 0 B。没有取得 panic 调用栈、PAC 结果或 SGI1 记录。用户手动进入 fastboot，主机确认唯一 bootloader、b 槽和 64 MiB `boot_b`。

本地 XNU 的 `console_io_allowed()` 在早期启动阶段之后对关中断的控制台写入报相同 panic。r3 新增的 `IOLog` 位于以 splsched 调用的 `PLJ110CPU::initCPU()`，与用户看到的 panic 一致。r4 在该入口只采样，利用已有 `initialized` release/acquire 发布每核结果。启动器在每核 `processor_start` 前打印 begin，等待 SGI1 后打印含结果的 end。r4 只覆盖冷启动八核，恢复和 EL0 仍单独验收。
