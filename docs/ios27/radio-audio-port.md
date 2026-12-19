# iOS 27 (24A446) 通话/短信/音频用户态载荷移植（0051）

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

分支 `fix/ios27-radio-audio-port`，基线 main `cf6d370b`。主机离线工作：无 adb、fastboot、镜像或设备读写，也没有下载任何 Apple 制品。
本文把**观察 / 推断 / 主机验证**分开写；编译通过不证明硬件或 CommCenter 行为。

**状态（2026-12-15）：本文是 r51 时期的历史记录。** `0051-radio-audio-before-systemos.patch` 已从仓库删除（历史实验，需要时从 git 历史取回）；当前路线在 0049、0052 之后用 0053，不要叠加 0051，见 [plj110/xnu/ios27/README.md](../../plj110/xnu/ios27/README.md)。

## 1. 观察（r51 日志 `~/ios27-d93-r51-usb.txt`）

- 行 1923 `PLJ110 Setup: 24A446 preferences before SystemOS errno=0`：0045 在 SystemOS 联合挂载**之前**写 `/private/var/mobile/...` 成功，说明联合前根盘（Rave24A446.D93OS，disk1s1）可写，且 `/private/var` 在这块根盘上（0045 注释同样写明）。
- 行 1942 `PLJ110 SystemOS: /dev/disk3s1 union / errno=0`：只读 SystemCryptex 作为上层，联合挂在 `/` 上（`MNT_RDONLY|MNT_UNION`）。成功后 `plj110_apfs_window_open` 不再执行。
- 行 1945–1954：联合**之后**的安装全部 errno=30（EROFS）：CBN、TORCH、CAMERA、MIC/HAPTIC/SPEAKER HAL（`plj110_hal_direct ... created=0 verify errno=30 (no union)`，第一次 `plj110_bbfw_directory` mkdir 就穿到只读上层）、UI bridge。
- 行 2159–2160、2874–2900：`PLJ110 BBFW: logging setup errno=30`、`firmware integration errno=30; ... without declaring ABM ready`（`/usr/standalone/firmware/Baseband/Mav17` 与 `/private/preboot/<hash>/...` 目录创建均 30），发生在 launchd exec 之前的同一函数里，同样在联合之后。
- 行 2152–2158：`PLJ110 CCGATE: cache lookup errno=2; not touched`、`PLJ110 SIRI: ... cache layout errno=22`：CommCenter/SpringBoard 的缓存补丁按 20H392 的 `dyld_shared_cache_arm64.NN` 文件名找缓存，24A446 是 `dyld_shared_cache_arm64e.NN` 多子缓存，直接找不到。
- 行 5360–5378：用户态已打开 `AppleBaseband` user client，并有 UIM QMI 请求（`PLJ110 BB: QMI request to UIM(0xb)`），即内核桥与 24A446 的 ABM/CommCenter 已接触。本日志里没有 `PLJ110 CALL`/`WMS` 事件行，不能据此判断短信/语音桥的其他故障原因。

## 2. 载荷与钩子清单

“内核专属”指没有任何用户态文件或注入，无需移植。

| 项 | 20H392 机制 | 用户态产物 / 目标 | 24A446 状态 |
| --- | --- | --- | --- |
| QMUX/ABP 桥、AT 桥、WMS/短信、VOICE/CallList、DPMAIF、MIPC WDS、PDP 辅助、ADSP/音频 DSP | 内核仿真 AppleBaseband IOKit 与 QMI，原厂 CommCenter 不改 | 无。`docs/telephony/call-ios-bridge.md` 明写“当前 CommCenter launchd cache/plist 没有 call 注入环境”“日常构建没有 call 用户态 provider，未添加空注入 stub”；`plj110/baseband/README.md` 写“保留原始 20H392 用户态” | **内核专属**。任务前提中的“CommCenter 侧通话桥/短信注入载荷”在仓库里不存在，没有可重建的用户态 provider |
| CBN 运营商包 | `plj110_carrier_cbn_install.inc`，PID1 写 `/System/Library/Carrier Bundles/iPhone/...` 和 `46015 -> CBN_cn.bundle` | 原厂 54.1.0 CBN 文件（数据，无架构） | 0051 联合前安装。24A446 的运营商包格式/扫描路径未核对 |
| BBFW 固件目录与 logd 选项 | `plj110_baseband_firmware.inc`：`/usr/standalone/firmware/Baseband/Mav17` 与 preboot 副本；`/private/var/preferences/Logging/Subsystems/*.plist` | 20H392 D22 的 11 个 Mav17 文件（数据） | 0051 联合前安装。`Mav17` 是 D22 名称，24A446 的 AppleBasebandManager 要的目录名/文件集**未核对**（见 §5） |
| CommCenter 能力闸（CCGATE 双卡/NR/DDS/槽位信号）、CCPLAN、CCBUNDLE、CCINTERNET、CCPSBARS | `kern_exec.c` 对 `dyld_shared_cache_arm64.31` 的固定文件偏移改写 + 页 CodeDirectory SHA-256（libCommCenterBase 等，见 `plj110_ccgate` 表：57593752、57594288、…，hash 位 103577665） | DSC 文件内容（无独立载荷） | **未移植**。偏移、指令字、页号、哈希全部属于 20H392 arm64 缓存；24A446 的 arm64e 子缓存、页哈希位置、函数布局都不同。需要 24A446 字节才能重新推导（见 §5） |
| 激活弹窗抑制 | `plj110_carrier_activation_alert.inc` 改 `dyld_shared_cache_arm64.21` 的 `-[SBTelephonyManager _provisioningUpdateWithStatus:slot:]`（45755580，页 2792） | DSC 内容 | **未移植**。dscmap 显示 24A446 的 SpringBoard 逻辑在 `SpringBoard.framework`（缓存内 0x224a52000，子缓存 .36），不是独立可执行文件 |
| launchd.plist 关 Siri | `plj110_siri_off` 改 `/System/Library/xpc/launchd.plist` | 非电话/音频，列出备查 | r51 `cache layout errno=22`，未处理 |
| UI bridge | `plj110/display/statusbar.m`，PID1 写 `/private/var/plj110/display/libplj110-ui-bridge-<sha>.dylib`，exec 时对 SpringBoard 与 MobilePhone 追加 `DYLD_INSERT_LIBRARIES` | arm64 dylib，ObjC 方法替换（`UIStatusBar_Modern layoutSubviews`、`PHUIConfiguration screenSize`、`UIKeyboardImpl setFrame:`），**无固定偏移** | 0051 联合前安装；`--arch arm64e` 已重建。`compatible_uikit/compatible_mobile_phone` 以 20H392 的 LC_UUID 为门，24A446 上会打印 “UUID mismatch; no hook” 而不挂钩。要生效需 24A446 的 UIKitCore/MobilePhone UUID 与选择器类型编码 |
| PLJ110Microphone / PLJ110Haptic / PLJ110Audio HAL | AudioServerPlugIn 包，`plj110_hal_direct` 直写 `/System/Library/Audio/Plug-Ins/HAL/<name>.driver`，4 个文件含 ad-hoc 签名 | 4 个文件的包，由 coreaudiod 按 CFPlugIn 加载；公开 AudioServerPlugIn ABI，无私有偏移 | 0051 联合前安装；已按 arm64e 重建。coreaudiod 在 24A446 的 HAL 目录、库验证与签名放行**未核对**（§5） |
| micctl / audioctl | 主机调试工具，未嵌入内核 | arm64 可执行 | 已有 `--arch arm64e` 构建，不属于启动载荷 |
| BT 音频/设置诊断注入（`plj110_bt_audio_exec_env`、`plj110_bt_settings_exec_env`） | 对 `/usr/sbin/coreaudiod`、Preferences 注入 | 蓝牙诊断 dylib | 归任务 A（0050） |
| AppSync | SpringBoard/installd 注入 `UniXNUAppSync.dylib` | 用户态运行库 | 与电话/音频无关；r51 日志 `PLJ110 APPSYNC: runtime missing` |
| torch / motion / camera / HEVC 桥 | 对 mediaserverd、backboardd 注入 | arm64 dylib | **本次刻意不移动**：未重建为 arm64e，联合前安装后会被注入到 arm64e 进程，dyld 失败会拉倒进程；保持现状（EROFS、不注入） |

## 3. 改了什么

### 3.1 内核：`plj110/xnu/ios27/0051-radio-audio-before-systemos.patch`（已删除，见 git 历史）

只改 `bsd/kern/kern_exec.c`（不动 overlay 清单，不碰 0044 的行，便于与 0050 叠加）。接在 0049 之后。

- `plj110_radio_audio_preinstall()` 在 `plj110_mount_systemos` **之前**调用既有安装器：CBN、MIC、HAPTIC、SPEAKER、UI bridge、BBFW，结果缓存。条件：APFS 根、PLJ110、PID1、`plj110_preunion`（默认 1，=0 回到旧顺序）。各安装器原有的启动参数门（`plj110_bb`、`plj110_ui`、`plj110_audio` 等）不变，未启用时返回 0。
- 联合之后原有调用点原样保留，宏把它们重定向为返回缓存结果，因此每个安装器只执行一次，旧日志行也仍然出现。
- `plj110_radio_audio_union_verify()` 在联合后用既有的 `*_bundle_equal`/`plj110_bbfw_equal` 读**合并视图**，打印 `PLJ110 RADIO PRE: ... union view errno=N`。这是设备上的验收点，主机不能代替。
- UI bridge 仅当生成文件带 `PLJ110_UI_BRIDGE_ARM64E`（`display/build.py --arch arm64e` 写入）才安装；否则 `plj110_ui=1` 时记 EBADARCH，不注入 arm64 dylib。

### 3.2 构建脚本

`plj110/audio/build-microphone.py`、`plj110/audio/build.py`、`plj110/haptic/build.py`、`plj110/display/build.py` 增加 `--arch arm64|arm64e`（默认 arm64，行为不变）。用法：

```sh
export DEVELOPER_DIR=/Users/tosasitill/Downloads/Xcode.app/Contents/Developer
python3 -I plj110/audio/build-microphone.py --developer-dir $DEVELOPER_DIR --arch arm64e --out plj110/out/NAME/mic
python3 -I plj110/audio/build.py --developer-dir $DEVELOPER_DIR --arch arm64e --embed --out plj110/out/NAME/speaker
python3 -I plj110/haptic/build.py --developer-dir $DEVELOPER_DIR --arch arm64e --out plj110/out/NAME/haptic
python3 -I plj110/display/build.py --developer-dir $DEVELOPER_DIR --arch arm64e --out plj110/out/NAME/ui
```

这些脚本会改写所在检出的 `plj110/kernel/generated/plj110_*_hal.inc`、`plj110_ui_bridge.inc`（被忽略的生成文件）。真正用于候选的内核构建所在检出必须先这样重新生成，否则嵌入的仍是 arm64。

## 4. 主机验证

| 项 | 方法 | 结果 |
| --- | --- | --- |
| arm64e 载荷 | `xcrun lipo -archs`、`otool -hv`、`dyld_info -fixups`（Xcode 15.0.1，iphoneos17.0 SDK，`-target arm64e-apple-ios16.0`） | 四个 Mach-O（PLJ110Microphone、PLJ110Audio、PLJ110Haptic、libplj110-ui-bridge）与 micctl/audioctl 均为 `arm64e`，`cpusubtype E USR00`（与 NativeV2 的 subtype 2 一致）；GOT 为 `auth-bind`，三个 HAL 各有 22 项 `auth-rebase`（UI dylib 7 项，含 ObjC 方法表）；ad-hoc 签名通过 `codesign -dv`。UI dylib sha256 `7a6308a0…98ea`，124,992 B |
| 0051 可应用 | 在 24A446 已打补丁树（`plj110-a623f7551ea5/work`，含 0004、r39 列表、0044–0049）的 `kern_exec.c` 副本上 `git apply --check`，再正向应用和反向检查 | 均通过；应用结果与编译用文件逐字节相同 |
| 0051 可编译 | 用该树 `kern_exec.o.json` 的原始 clang 命令（arm64e、RELEASE、PLJ110）把应用后的 `kern_exec.c` 单文件编译，生成文件用 arm64e 载荷 | rc=0；新增代码无告警；`strings` 可见 `PLJ110 RADIO PRE` |
| 不覆盖 | 未启动完整内核构建；未写主检出与其他 worktree | — |

不能由主机证明：联合视图是否能看到下层新目录/文件（0044 的 Metal 已在同一结构上运行，但 HAL 目录是新的合并目录）、coreaudiod 是否加载 arm64e ad-hoc 包、UI 注入、CBN/BBFW 对 24A446 的 CommCenter 是否有意义。

## 5. 未知与下一步取证（只列需要的 24A446 数据，不下载、不上机）

24A446 用户态二进制不在主机上。主机只有 `plj110/out/ios27-r34-offline/dscmap.json`（映像基址/子缓存）和零星页缓存（`pagecache` 中这些映像 0 字节命中），所以 §2 中所有“需 24A446 字节”的钩子都**没有**推导。下面是用 `plj110/out/ios27-r34-offline/dsc.py` 风格的只读定向读取要取的内容（地址为 dscmap 的映像基址，长度为到下一映像的上限，非真实 TEXT 大小）：

| 映像（24A446 DSC） | 基址 | 上限 | 子缓存 | 用途 |
| --- | --- | --- | --- | --- |
| libCommCenterBase.dylib | 0x2484d2000 | 0x111000 | .46 | 重新定位双卡/NR/DDS/槽位信号闸与 CCPLAN/CCBUNDLE/CCINTERNET/CCPSBARS 对应函数；取 `__TEXT` 页、arm64e 子缓存的 CodeDirectory 页哈希位置 |
| libCommCenterMCommandDrivers.dylib | 0x2487ca000 | 0x28f000 | .46 | IMS 能力、VOICE/WMS 命令驱动（`call-ios-bridge.md` 的 20H392 证据对应物） |
| libCommCenterKCommandDrivers / CommandDrivers | 0x248629000 / 0x2485e5000 | 0x1a1000 / 0x44000 | .46 | 厂商驱动选择 |
| AppleBasebandManager / Services / Link | 0x253deb000 / 0x253e22000 / 0x253dde000 | 0x37000 / 0x1e000 / 0xd000 | .48 | 固件目录名与 `BootControllerLegacy::prepare` 对应逻辑，决定是否仍需 Mav17 |
| libATCommandStudioDynamic.dylib | 0x2beaec000 | 0x65000 | .71 | QMI 客户端导出（20H392 文档引用的 `qmi::Client::send`） |
| CoreAudio.framework/CoreAudio | 0x229758000 | 0x6ad000 | .38 | HAL 插件目录、库验证 |
| SpringBoard.framework/SpringBoard | 0x224a52000 | 0xd1a000 | .36 | `SBTelephonyManager` 激活弹窗 |
| UIKitCore | 0x18485a000 | — | .01 | 取 LC_UUID 与 `UIStatusBar_Modern` 类型编码 |

另需磁盘上的小文件（路径，只读）：

- `/Applications/MobilePhone.app/MobilePhone` 的 Mach-O 头（LC_UUID）。
- `/usr/sbin/coreaudiod`（或 24A446 实际的音频服务可执行）与其 launchd plist：确认谁加载 `/System/Library/Audio/Plug-Ins/HAL`，是否带库验证。
- 目录列表：`/System/Library/Audio/Plug-Ins/HAL`、`/System/Library/Carrier Bundles/iPhone`、`/usr/standalone/firmware/Baseband`、`/private/preboot/<hash>/usr/local/standalone/firmware/Baseband`（在根盘与 SystemOS 上层各看一次，判断联合合并后是否有同名目录）。
- `/System/Library/CoreServices/SpringBoard.app/SpringBoard`、`/usr/libexec/CommCenter` 头与签名权限（确认注入、DSC 补丁路径能否继续成立）。

DSC 补丁（CCGATE 系列）还有一个结构问题：24A446 的缓存文件在只读 SystemOS 上层。联合前它们不在根盘，联合后写入 EROFS。要么在联合前以可写方式挂 SystemOS 改缓存，要么放弃缓存补丁改走别的方式；这需要单独设计，0051 没有处理。

## 6. 设备轮次的下一步（r51 时期的计划；当前路线已改为 0053，见上方状态说明）

1. 在要构建候选的检出里用 §3.2 的命令生成 arm64e 载荷（mic/speaker/haptic/ui），用新名字构建；allowlist 因嵌入内容变化必须同步（载荷嵌入内核，不是 mailbox）。
2. 候选内核补丁列表：0004、r39 列表、0044–0049，再加 0051（0050 由任务 A 提供，互不依赖）。
3. 上机只收串口：期望出现 `PLJ110 RADIO PRE: ... errno=0` 六行和随后的 `union view errno=0`；若 `union view` 为 ENOENT，说明合并视图看不到下层新目录（然后看 `native-union` 补丁，而不是改安装器）。
4. 磁盘日志只在需要时取，并先征得同意。
