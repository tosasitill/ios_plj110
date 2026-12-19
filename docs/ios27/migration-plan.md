# PLJ110 iOS 27 移植计划

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

状态（2026-12-15）：这是 2026-12-11 的计划文档，下列阶段表保留为当时的方案。24A446 的实机启动已在推进，当前状态、构建入口（`./plj110`）和下一步见 [NOTES.md](../../NOTES.md) 与 [AGENTS.md](../../AGENTS.md)。

2026-12-11。首个目标拟定为 **iOS 27.0.1（24A446），iPhone 16 Pro（iPhone17,1）**。UniXNU 已列出该手机的 IPSW。参考内核从该项目验证过的开源 XNU 12377.121.6 起步，并记录它与 24A446 捐赠 kernelcache 的实际版本及 ABI 差异。PLJ110 以 `main@dcec68a1` 为计划基线，现有实机交接还包括 `feat/promotion-120hz@d67423f5`。 [UniXNU 镜像清单](https://unixnu.com/guide/requirements) · [UniXNU arm64e 配置](https://unixnu.com/porting/arm64e)

## 参考机型

| 参考 | 已有证据与用途 |
| --- | --- |
| 小米平板 6S Pro `sheng`（SM8550） | UniXNU 主参考，跑 iPadOS 27.0.1，捐赠机型为 M5 iPad Pro。项目有 24A446 主屏和 GPU 实机记录。用于对照原生 PAC、多核初始化、arm64e 构建和 fileset 链接。设备目录记录的修订为 `279a5668eb4268dfbdc4f9ec607c4edb84263460`。 [设备目录](https://github.com/UniXNU/UniXNU/blob/main/devices.toml) · [实机记录](https://unixnu.com/devices/sheng) |
| 小米 13 `fuxi`（SM8550） | ios-plj110 衍生项目。其 iOS 27 迁移文档保留原 loader、payload、ADT 和日志，展示如何分建 8796 与 12377。文档所述 27 方案仍待设备验证，采用 4 KiB 及不同手机 IPSW。 [fuxi iOS 27 迁移](https://github.com/bangprovn/ios-fuxi/blob/main/docs-lanes/ios27.md) |
| 小米 13 Ultra `ishtar`（SM8550-AB） | 社区 iOS 27.0.1 手机参考，捐赠机型是 iPhone 16 Pro Max（iPhone17,2）。公开状态是配置及主机检查，用于对照手机 profile、机型身份与输入清单。 [ishtar 仓库](https://github.com/markakash/UniXNU-ishtar) |

PLJ110 路径以 MT6993 LK 直启和现有 16 KiB 页为起点。Sheng 的 UEFI、4 KiB TCR/pmap 参数、SM8550 SMP/PSCI 和外设参数归各自平台所有。首个候选分别核对 XNU 页、地址宽度、映射与保护位、内核集合布局及 dyld 映射对齐。 [PLJ110 启动合同](../../plj110/README.md) · [UniXNU arm64e 要求](https://unixnu.com/porting/arm64e)

## 阶段与验收

| 阶段 | 工作 | 进入下一阶段的证据 |
| --- | --- | --- |
| 0. PAC 与输入审计 | 阅读仓库现有 LK shim、CPU 上电、异常向量和原厂离线材料。对照 UniXNU `profiles/arch/arm64e`、27 OS 层、XnuPrelink，定位硬件无关的 PAC 代码及工具链依赖。固定 UniXNU、XnuPrelink、Apple XNU、IPSW 和 ABI 输入版本；核对现有工具链能否产出目标 arm64e Mach-O 与签名指针重定位。 | 给出输入清单、补丁归属、boot CPU/次核 PAC 验证设计及 16 KiB 差异表。Apple 文件走固定私有输入布局。 |
| 1. 原生 PAC 平台验证 | 单独准备早期启动候选，复用 PLJ110 loader、最小 ADT、USB 日志和已知内存布局。从单核推进至全部启用的核心，在授权后验证 PAC、异常、定时器和 16 KiB 映射。 | 实机逐核确认进入 EL1 后指令与密钥寄存器可用，用户态 PAC 往返正常，次核和恢复路径维持正确密钥状态。 |
| 2. 12377 arm64e 内核与 KEXT | 由 `plj110/xnu/build-xnu.sh` 增加独立配置，overlay 沿用 `recipe.json` 和 `link-order.txt`。梳理 24A446 捐赠 kernelcache 的 fileset、authenticated fixups、kext 依赖、符号与早期 crypto 注册。以 iPhone17,1 的实际资产验证，按 donor build、型号和内容标识固定映射。 | 主机记录 arm64e 产物、fixup 和最小依赖闭包，必需符号均有确定目标。实机逐段确认 fixup、IOKit、核心 kext 和存储设备初始化。 [XnuPrelink](https://github.com/UniXNU/XnuPrelink) |
| 3. iOS 27 启动到桌面 | 先用隔离启动介质验证最小根路径。分别对照 OS、SystemCryptex、Data、APFS 卷角色、机型属性、dyld shared cache 与启动服务。按顺序观察根挂载、launchd、backboardd、SpringBoard，再接 PLJ110 原生显示、触控和 USB。 | 同一候选日志能串起实际挂载、PID 1、可交互桌面和授权后的恢复路径。持久化前单独验证存储布局及回滚。 |
| 4. 全量功能迁移 | 按子系统清点 20H392 依赖。逐项迁移 GPU、音频、Wi-Fi/蓝牙、双卡/短信、传感器、相机、休眠与功耗。重新核对插件的 arm64e ABI、私有接口、签名和 allowlist。 | 对照 16.7.16 已有实机证据逐项验收。以实测区分桌面启动、GPU 渲染、通话注册、双向音频、真实短信和 120 Hz 呈现。 |

## PAC 的首个决策点

- **CPU 与固件路径**。MediaTek 公开资料确认 Dimensity 9500 有 C1-Ultra、C1-Premium、C1-Pro。PLJ110 经 LK 进入后仍要逐核核对地址和通用 PAC 能力、密钥寄存器的 EL1 可用性、EL0/EL1 的签名认证行为，以及是否有更高异常级拦截。日志只记能力、核号、异常级和结果。 [MediaTek Dimensity 9500](https://www.mediatek.com/products/smartphones/mediatek-dimensity-9500) · [UniXNU PAC 硬件检查](https://unixnu.com/porting/arm64e)
- **arm64e ABI 与密钥生命周期**。上游参考用设备上的 PAC 对 authenticated fixups 签名，因此芯片无需复刻 Apple 的签名算法。分别验收 kernel fileset 和 dyld 生成的签名指针，并覆盖异常返回、上下文切换、跨核调度与唤醒。UniXNU 文档所述每次启动共享一组密钥，跨进程 PAC 隔离是 PLJ110 单独的设计与验收项。 [UniXNU 指针认证实现](https://unixnu.com/porting/arm64e)
- **判定**。PAC 或页表门槛失败，记录最早失败级别与核心，优先定位 LK、固件和 CPU 初始化。若通过，再推进 24A446 kext 和用户态。阶段 0 的具体交付物是 PLJ110 与 sheng 的 PAC/页表差异表，以及只报告结果的最小探针设计。

本轮仅完成公开资料和仓库静态调研。没有构建或 CI 产物，也没有设备操作。后续设备候选使用唯一名称及 `boot-device.json`（计划当时的写法；iOS 27 现用 `plj110/build/boot-ios27.json`，经 `./plj110` 构建，`boot-device.json` 属 iOS 16 旧流程），首次设备验证须单独授权。PLJ110 的设备验证路径以 `boot_b`、新 USB 日志和项目现有的恢复流程为准。
