# iOS 27 蜂窝：Mav24 内核侧方案（2026-12-13）

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

状态（2026-12-15）：下文是 2026-12-13 的方案。其后 0055 已让 CommCenter 与 abm-helper 读到 `hw.model` = D93AP，coachz 仿真器回答 Mav24 芯片号 0x002AF0E1，并在 SystemOS 之前安装稀疏的 Mav24-3.02.02 固件视图；0059 补了 preboot 路径。细节见 [plj110/xnu/ios27/README.md](../../plj110/xnu/ios27/README.md)，当前进展见 [NOTES.md](../../NOTES.md) 第 4 节。

## 根因（r62a 磁盘日志 + 24A446 DSC 反汇编）
- ABM 每次启动都报 `failed creating BBUpdaterExtremeRef` / BBUpdater error 4，发生在任何 PCI 控制调用和 sahara 之前。
- libBBUpdaterDynamic `BBUpdaterDetermineVendorandPlatform` 用 `sysctl hw.model` 调 TelephonyCapabilities 设置硬件型号，再取厂商。
- libTelephonyCapabilities（基址 0x1cd3a7000）0x1cd3b5674 的跳转表把产品编号映射到厂商：编号 < 0x72 返回 0。D22AP（iPhone X）在 iOS 27 落在这里，于是 "Unable to determine radio vendor"。
- iOS 27 BBUpdater 只剩 EUR20/EUR25 加载器（EUR10/13/16 已删），现有 coachz 仿真实现的 Mav17/EUR13 流程不再可用。

## 方案（全部在内核侧，不加用户态插件）
1. 身份：CommCenter 进程（BBUpdater 在其内）读 `hw.model` 时返回 D93AP。24A446 本来就是 iPhone17,1/D93AP + Mav24 的系统，所以这个型号一定能映射到受支持的高通产品。ADT `baseband-chipset` 同步为 mav24，MG 缓存按 plj110_mgwipe 规则重建。
2. 固件：Mav24 bbfw 取自 iPhone17,1 24A446 IPSW（只按 HTTP Range 取了这一个成员）。
   - 存放：`.local/plj110/baseband/Mav24-3.02.02.Release.bbfw`，sha256 39cbc0b0bc78dd40acfafa674686e30b7206c5a0e219a9a49803402dc6fb17ad；解包到 `.local/plj110/baseband/Mav24-24A446/`。
   - ChipId 0x002AF0E1，SBL 0xBC0075FA。
   - 解包后约 180 MB（qdsp6sw 112 MB、bbcfg 64 MB），放不进 64 MiB 的 boot_b，安装方式待定（后续 0055 改为稀疏视图安装，见 `plj110/tools/baseband_firmware_mav24.py` 与 `plj110/xnu/ios27/README.md` 的 0055 一节）。
   - 24A446 BBUpdater 允许缺少 bbticket（"missing bbticket image - this is allowed for now"）。
3. 仿真：coachz 仿真器补 EUR20 的设备端，镜像照旧收下丢弃。要实现的部分：
   - BHI 执行环境；
   - sahara（含 hash table / config 命令）；
   - Apple PL/DALE 命令：SEND_DEVCFG、RECV_BOOT_MODE、SEND_DDR/RECV_DDR、SEND_CAL_IMG、SEND_PROVISIONING_MANIFEST、BBCFG_HASH_TABLE/SEGMENT、POWER_TABLE、BUNDLE_IMG、DYNAMIC_IMG、ROOT_MANIFEST、RECV_BB_CAPABILITES、RECV_NONCE、RECV_HW_INFO、READ_PUBK_HASH；
   - 之后沿用现有的 QMI 桥。

## 待做（离线）
- 从 libBBUpdaterDynamic（基址 0x20ec9a000，已完整导出）反汇编 BBUEUR20Loader / BBUEUR20Programmer 的包格式和 ACK 值。
- 确认 BBUpdater 对镜像文件做了哪些校验（ELF/hash 段、bbfw 目录结构、个人化路径），以决定能否用截断的镜像。
- 确认 24A446 ABM 对 Mav24 所需的 AppleBaseband* 类名和属性（D93 内核用 AppleBasebandPCIMAVControl / AppleBasebandPCIMHIInterface）。
