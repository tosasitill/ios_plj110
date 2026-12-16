# ios_plj110 当前交接（2026-12-16）

OPPO Find X9（PLJ110，MT6993，16 KiB 页）上的 iOS 27（24A446，保留 D93 身份）。长期规则见
[AGENTS.md](AGENTS.md)。本页只放当前状态、固定输入和下一步；逐轮历史见第 6 节。

## 1. 当前状态

### 2026-12-17：夜间任务独立主机检查点

本次整合只纳入以下独立改动；不是昨晚 `r2112` 镜像的源码，也没有构建或刷入新镜像。
原 `fix/ios27-six-subsystems` 工作树及其未提交内容保持原样。以下较早的候选和设备状态为历史记录。

| 链路 | 本次提交及证据 | 尚待核实 |
| --- | --- | --- |
| NativeV2／壁纸 | `024397de`：两种 2D 颜色纹理视图、私有堆布局和稀疏着色核心的 TLS/WLS 尺寸。集成后 Rust（`x9nm-plan`、`x9nm-ffi`）268 项通过、5 项跳过；ObjC++ 堆与视图 ASan/UBSan 用例通过。 | 壁纸过曝与新增仍需分开验收；`r2110` 采集窗口未见 GPU 故障不代表二者解决。 |
| Wi-Fi | `16f5a5cb`：信道列表、信标缓存、扫描结果和失败重读；主机 ASan/UBSan 回归通过。 | 未验证关联、DHCP、路由和网页访问。未修改蜂窝或证明蜂窝联网。 |
| 音频 | `306d398a`：AP-only 路径没有真实保护及校准证据时不注册扬声器，并保留麦克风共享资源；主机 ASan/UBSan 回归通过。 | 未验证实际发声、录音或振动，需要真实硬件和匹配调校。 |
| 触感 | `7ee447f6`：初始化和空闲探测不等待驱动锁；一次忙保留旧状态，连续忙或硬错误撤销；启动仍须拿到新的合格状态。Actuator 5 组及 HAL 帧 ASan/UBSan 回归通过。 | 未证实实际振动、平台固件就绪或系统 XPC 超时根因已解决。 |
| Safari、相机、蓝牙 | 本次无新改动。 | 分别需要验收真实网页加载、预览／拍摄／保存、扫描／连线／音频。 |

**原工作树复审**：`74b372f6` 单独补入 Wi-Fi 关联请求的新旧定长布局解析。
主机 ASan/UBSan 通过关联与扫描两套；独立 ABI 夹具编译为 arm64e，未进行完整镜像构建或真机测试。
现有认证保持不变，未支持的扩展请求直接拒绝；未验证真实关联、DHCP 或互联网访问。
保留更窄的 NativeV2 处理和独立声学设备时钟，不宣告未经证实的固件／设备就绪。

未纳入原工作树的混合补丁、生成清单、设备配置或私有日志。下一轮设备验收需从已审查源码生成一致的
插件与镜像，按仓库约定核对配对版本，再分别记录可复现的实机结论。

- **外设验收交接**：音频与振动、蓝牙、相机、Safari 的独立改动已合入本地 `main`。
  音频只报告已证实的能力；当前没有可用于播放验收的扬声器保护校准证据，不使用 r2108 候选。
  主机只验证了保护属性不误报、I2C 读取失败不宣告就绪、蓝牙固件失败正常退出、相机模拟预览和录像、
  以及 WebKit 资源/路径诊断。尚未上机，不能据此判定出声、振动、配对、相机拍摄或网页渲染成功。
  蜂窝附着调度主机回归通过；基带复位后的通道并发回归尚未通过，分开处理。

- **源码**：分支 `x9-mav24-bbcfg-20261215`（`27ab81a0`，领先 `main` 9 个提交），加上仓库结构整理
  （`refactor/repo-layout`）。最近的内核工作是 Data 卷：0059 在 SystemOS 联合挂载后挂原厂 Data 卷，
  0060/0061 诊断查找与设备名，0062 把 Data 卷作为容器的 `<root>s2` 挂载，`27ab81a0` 发布 Data 卷 fstab。
- **最新候选**：插件 r2103（`x9/out/plugins-sil-2103`，allowlist 已更新在
  `x9/kernel/generated/x9_render_external_manifest.h`），boot
  `x9/out/ios27-x9-fileset-sweet-plj-20261215-194104-40901c07-r2103-boot-r1/boot.img`（18,649,088 B）。
  日志 `.local/x9/logs/plj-20261215-194403-630c3fc1-usb.txt`。
- **r2103 实测**：启动到 tzinit 时 panic，原因是新 32 GiB 根容器里的 Data 卷（role 0x40）是空的，
  没有 `/private/var`。
- **根盘修复（已完成写入，未启动验证）**：在 Mac 上重建了
  `.local/x9/apfs/new32g/container.img` 的 Data 卷。按用户要求**只跳过 setup，不跳过数据迁移**：
  删除了 `/mobile/Library/Preferences/com.apple.migration.plist`，sidecar 中
  `migration_marked_complete=false`、`setup_marked_complete=true`。与手机上原文件的差异
  （5141 段，733,773,824 B）已由 `/data/local/tmp/x9write.sh` 经 `pinfile rawwriteat`
  逐段探测后写入 `ios27-24a446-new32g.img`（`/dev/block/sdc100`），日志 `WRITE_DONE 5141`，无失败。
- **手机**：Android，adb 可用。
- **已知未通过**（r93–r96 用户实测）：声音、振动、蜂窝数据、相机。r96 用户反馈交互卡顿。
  显示：D93 1254×2760 原生画布对应 1256×2760 面板，SpringBoard 可加载 NativeMetal 插件。
- **相机与媒体（开发分支既有主机结果，尚未上机）**：新增独立 CameraCheck 和平台工厂 ABI 组件。
  合成输入覆盖前后 1080p30/60、后置 4K30、HEIC 及带 AAC 的 MOV。未安装或注册工厂，
  系统相机仍未确认发布设备；物理 60 帧链路未验收，不开放前置 4K 或 4K60。
  独立导出的 HEIC 色条最大误差 2/255；1080p HEVC 12 帧回读与 19,200 个合成 PCM 采样通过。
- **快充（主机路径，尚未上机）**：PPS、厂商会话、保护状态与读取回执已接到驱动框架，
  已在主机覆盖改档、续约、保护通知和中断分发，但物理控制器和必需的保护所有者尚未注册。
  没有实测合同或输入功率；ADC 支路不能当作经校准的总输入。
- **蓝牙（主机对象，尚未上机）**：加入 UART.SK 及验收对象，不注册系统服务；
  仍缺平台授权的板端提供者。扫描、配对、蓝牙音频尚未验收。
- **音频与振动（主机路径，尚未上机）**：补 arm64e 麦克风构建、Actuator 通知有限重试及
  D93 音频资源预检。现有 System 资源缺对应的调校文件；既有日志见虚拟设备构图失败和触感初始化中止。
  预检不等于原生音频路由可用，也未验证实际发声、录音或振动。
- **壁纸（离线定位，未修复）**：已有开机记录证实 Data 挂载成功。PosterBoard 数据库 59→61 迁移反复失败，
  发布端未建立仓库，SpringBoard 没拿到活动壁纸场景；设置弹页另见空数据断言。
  首次迁移失败的底层错误未公开，不能据此把原因归为 GPU、文件保护或缺图。
- **iOS 27 外设整合分支（候选已构建，主机验证通过，未上机验收）**：工作树
  `.worktrees/ios27-peripherals`（分支 `feat/ios27-peripherals`，未提交），覆盖音频、振动、手电筒、
  蓝牙与未加密 APFS 数据保护五条链路：
  - 补丁 `0066-x9-apfs-unencrypted-dataprotect.patch`：在未启用 `MNT_CPROTECT` 的 APFS 卷上，
    于 `VNOP_COMPOUND_OPEN` / `VNOP_CREATE` / `VNOP_MKDIR` / `VNOP_COMPOUND_MKDIR` / `VNOP_SETATTR`
    校验并剥离 `va_dataprotect_class`（返回前恢复 active/supported），在 `VNOP_GETATTR` 与
    `vfs_attrlist.c` 对未返回类回填 `PROTECTION_CLASS_D`。
  - 补丁 `0067-x9-d93-peripherals-setup.patch`：注册 `AppleCamera` IOService；PID 1 挂 SystemOS 前
    建立 D93/AID8016 音频、AU 预设与 CMCapture 指向 D421 的符号链接，按哈希原子刷新 arm64e HAL
    与嵌入的 `/System/Library/MediaCapture/ISP.mediacapture`、`/usr/libexec/x9/BlueTool`，并在
    `x9_bt_sk=1` 时将 `/usr/sbin/BlueTool` exec 重定向到 `/usr/libexec/x9/BlueTool`；MobileGestalt
    epoch 升至 `D93AP2`。
  - 内核设备权限与启动参数：`audiomxd` 可访问 `/dev/x9-haptic` 与 `/dev/x9-mic`（并补齐麦克风与扬声器
    懒绑定），`cameracaptured` 可访问 `/dev/x9-torch` 与 `/dev/hakios-camera`；`mkadt.py` 补齐
    `/product/audio`、`builtin-mics`、`power-control-features`、`front-flash-capability`、`bluetooth-le`
    与 `bluetooth-lea2`；`boot-ios27.json` 开启 `x9_bt_sk=1`、`x9_camera=2`、`x9_dsp_boot=0`、
    `x9_mic_boot=0`；`plj` 的 `compile_boot` 集成 `camera27` 与 `bluetool27` 生成步骤。
  - **115627 实机日志观察**（`.local/x9/logs/plj-20261216-115627-d979f3c4-usb.txt` + 磁盘统一日志，
    0 panic，手机已回 Android 断开）：
    - **MGWIPE**：`X9 MGWIPE: cache not removed errno=30`，原因是 `/private/var` 已挂 RW 但 `/` 为 RO，
      `x9_update_directory` 先调 `mkdir("/private")` 在只读根上直接返回 `EROFS`，导致新 ADT 能力未生效。
    - **相机**：`ISP.mediacapture` 已安装并被 `cameracaptured[64]` 载入，但 `ISPCaptureDeviceCreate`
      返回 `-12780`。反汇编 24A446 `BWFigCaptureDeviceVendor` 证实第 2 参数为 `CFStringRef`
      （`"com.apple.CMCapture"`）而非 `CFDictionaryRef`，被 `entry27.c` 类型检查直接拒掉。
    - **音频与振动**：`X9Audio`/`X9Haptic`/`X9Microphone` 均加载并激活；`audiomxd` 报
      `/System/Library/Audio/Tunings/AID8016/AU/aumx-3dem-appl.aupreset` 缺失，`VAD [vdef]`
      建 `Speaker` `PreDSP` 后未建 `PostDSP` 即退回 `Null_Device`（`'nopt'`），`com.apple.audio.hapticd`
      XPC 超时（`Code=4099`）。需在 MGWIPE 生效后复测。
    - **蓝牙**：MT6653 固件会话、`X9BlueTool27Daemon`、`UART.SK` 与约 40 条标准 HCI 命令均成功；
      原厂 24A446 `bluetoothd`（UUID `8E49197B-E6BC-3F3B-A8D3-DF4BEDD37F01`）默认走 Broadcom 路径，
      发 8 条 Broadcom 私有指令（`0xfd3c`..`0xfce2`）收到 `0x0f Unknown Command` 后每 ~16 s 退出 1。
    - **移动数据**：5G NR SA 注册、WDS 绑定（`0x00A2`/`0x00AF`/`0x004D`）与 DPMAIF 正常；`CommCenter`
      因激活票据门控（`kDataContextDeactivateServiceNotProvisioned`）未发 `WDS 0x0020`（按仓库约定
      不伪造票据或绕过激活校验）；另 `ApplePDPHelper` 对未挂载的 `unit >= 4` 有 24 次 `Block PDP traffic`
      `0xE00002C2`。
  - **本轮离线修复与主机验证（新候选未上机）**：
    - `0067-x9-d93-peripherals-setup.patch`：修 `bsd/kern/x9_update_install.inc` 中 `x9_update_directory`
      先 `vnode_lookup` 确认已有目录再按需 `mkdir`（解决只读根上 `MGWIPE errno=30`）；补建
      `/System/Library/Audio/Tunings/AID8016/AU/aumx-3dem-appl.aupreset` → `D421` 符号链接。
    - `x9/camera/entry27.c`：`ISPCaptureDeviceCreate` 接受 `CFStringRef` 参数并向 `x9_camera_device_create`
      传入 `NULL` options 字典。
    - **主机验证**：`x9/camera/check27.sh` 与 `check27.sh --ios`（`ISP.mediacapture` sha256 `bd1a2b6896b70e72`）
      通过；`0066`/`0067` 零 fuzz 应用；完整 `./plj boot` 成功，产出
      `x9/out/ios27-x9-fileset-sweet-plj-20261216-130820-22dbad4a-r2103-boot-r1/boot.img`（18,743,296 B，
      与 `r2103` mailbox 配对，无需重写 mailbox）。
  - **待真机验收**：重连手机后刷入上述 `130820` 候选，确认 `MGWIPE` 成功清缓存、相机打开出图、
    以及新 MobileGestalt 缓存下音频/触感是否恢复；蓝牙 24A446 `bluetoothd` type-0 适配与移动数据激活门控
    仍为独立边界。
- **状态栏（离线定位，未修复）**：解锁桌面与设置页同见信号靠左、时间不显示。日志仍有分钟回调，
  共享布局选择优先排查；新旧 418/402 pt 画布与安全区记录仅是线索，尚无同版真机 A/B。
- **NativeMetal V2（既有主机结果）**：隔离分支上的增量状态、损坏区裁剪、上传环与屏障优化已在 main。
  原主机回归 252/252；合成局部重绘场景中，瓦片数从 13,667 降到 128。它不是实际刷新率或功耗验证。
  前端已按需分配回调数组，MSL 缓存未命中复用单个 16 MiB 栈线程。两项主机回归与
  [CPU 微基准](x9/metal/NativeV2/README.md)通过，三个 arm64e 对象编译通过；未打包或实机验收。
- **App 开关闪屏（r2103，日志观察，未验收）**：12-15 22:51 一轮配套系统与 USB 日志
  录下设置与电话合计 5 次进前台、5 次退后台。用 RTC 对齐后，5 次退出区间均有 backboardd
  纹理堆分配失败（如 USB 76.051 s 请求 6.64 MiB，最大可用块仅 388 KiB）；
  [纹理分配分支](x9/metal/NativeV2/objc/X9NMV2Resources.mm#L510)返回 nil。
  5 次打开均有 `SBCrossfadeView` 布局未更新，但并非每次都有纹理失败。
  部分快照在退后台后生成成功但写盘 `fcntl(EINVAL)`，不能解释当次过渡。
  21:01 旧轮电话退出有一次 `upload ring full`（257.572 s）；
  [提交错误分支](x9/metal/NativeV2/objc/X9NativeMetalV2.mm#L508)跳过该提交呈现，22:51 未复现。
  切换窗口无 TE 超时；没有逐帧画面，不能据此认定看到的闪屏与任一报错同帧。
- **App 开关闪屏（主机修复，未上机）**：同堆红测复现“已释放纹理的 GPU fence 已完成、
  用户态完成队列尚未更新，导致分配误报没空间”。自动纹理堆只在此类回收足以改变结果时
  查询零超时 fence，确认成功才尝试同堆重用；仍持有、未完成、故障的资源不动，
  也不扩堆。残余失败输出剩余空间、最大块、等待释放和已提交等待释放的字节数，
  便于区分实际压力、碎片或回收滞后。NativeV2 Rust 工作区主机测试 267 通过，5 项默认跳过；
  schema、FFI、v2 与记录头检查通过。尚不能证明 r2103 每次失败都属于此回收竞态，
  也没有改打开端的 SpringBoard 淡入逻辑。
- **App 闪屏 A/B 准备（组件已编译，未打包）**：A/B 基线为 `934fac3a`。
  Rust 1.98.0 离线将基线/补丁分开构建成 ARM64e 静态库，两份散列在
  本次 `x9/out/nmv2-app-flash-ab.*` 的 `AB-IDENTITIES.txt`；这不是设备包。
  `plj build` 本身不连接设备，但插件编译和打包写共享的 render 输出目录；
  暂无受支持的全隔离选项。完整打包要先与其他构建错开，并确认独立的配套清单和输出。

## 2. 环境与固定输入

### 2.1 工具

Mac（`ssh mac`，`~/ios_plj110`）：Xcode 15（`x9/build/local.json` 的 `developer_dir`）、
CLT、Homebrew LLVM/lld 22、ccache、Python 3.13、lz4。PATH 注意事项见 AGENTS.md 第 3 节。

### 2.2 iOS 27 固定输入（不能在清理 `x9/out` 时删除）

| 路径 | 用途 |
| --- | --- |
| `x9/out/ios27-xnu-ram-r1/` | UniXNU、iig、prepare.identity（`plj-boot.sh` 链接进每轮工作目录） |
| `x9/out/ios27-xnu-kext-r1/` | XnuPrelink、donor 参考（`donor.py prelink`） |
| `x9/out/plugins-sil-<rev>`、`x9/out/sil-root` | 当前插件包和 SIL 根，`plj` 用来核对 allowlist |
| `x9/out/plj.json` | 最近一次 boot / mailbox 配对记录 |
| `.local/x9/ios27/baseband/` | Mav17 外置基带包（`Mav17-external.pack`、`baseband-firmware.json`、`baseband_firmware.h`） |
| `.local/x9/ios27/generated/` | 私有生成头快照（固件、桥接、mav24 等），`plj` 会补齐工作树中缺的文件 |
| `.local/apple/ios27-24A446/` | 原厂 iPhone17,1 24A446 输入（`donor.py` 校验） |
| `.local/x9/apfs/new32g/` | 32 GiB 根容器镜像及 sidecar（Mac 侧工作副本） |

`python3 -I x9/build/prepare-local.py --check --ios27` 检查以上输入。

### 2.3 `.local/` 其他固定布局

- `dxb/`、`dxb-iosabi/`：iOS 16（xnu-8796）对象树。`apple/ios16-20H392/`、`apple/dsc-20H392/`：旧版原始输入。
- `references/`（UniXNU、hackios-xnu-kernel、XnuPrelink、OPPO MT6993 模块与设备树）、`vendor/`：上游参考。
- `x9/`：固件、modem、运营商包、根盘 manifest、日志（`x9/logs/`）与备份（`x9/backups/`）。
- `x9/work/x9-metal-render/`：Mesa iOS 构建（NativeMetal 编译器）。

## 3. 构建与设备

```sh
./plj status      # 配对记录，不连接设备
./plj build       # 新插件 + 新 boot.img，仅主机
./plj boot        # 按当前 allowlist 只编 boot.img
./plj cycle       # Android 下：编插件 → 更新 mailbox 与编内核并行 → 刷 boot_b 测试 → 回 fastboot
./plj android     # 恢复 Android boot_b
./plj fb          # 进入 bootloader 并核验
```

细节见 [x9/build/PLJ.md](x9/build/PLJ.md)。在 Mac 非登录 shell 里运行时，PATH 需要包含
Python 3.13、`/opt/homebrew/bin` 和 `/opt/homebrew/opt/llvm@22/bin`（boot 打包用 `llvm-objcopy`）。
内核补丁表在 `x9/build/plj-boot.sh`，补丁本身在 `x9/xnu/ios27/`。

设备流程（授权范围见 AGENTS.md 第 5 节）：

1. 只刷 `boot_b`，不支持 `fastboot boot`。root/mailbox 写入另行授权。
2. 实测结束先保全日志，再 `python3 -u x9/tools/ios-reboot-bootloader-usb` 回 fastboot，独立确认唯一设备、
   `is-userspace: no`、`current-slot: b`、`partition-size:boot_b: 4000000`，停在 fastboot 等待指令。
3. 恢复 Android 用 `/Users/tosasitill/boot.img`（67,108,864 B），刷写成功后才重启，确认唯一 adb 设备、
   PLJ110、`_b` 和 `sys.boot_completed=1`。

## 4. 下一步

1. **Data 卷验证**：在 Android 下只读列出手机上 `ios27-24a446-new32g.img` 的 Data 卷根目录和
   `/private/var`，确认 `com.apple.migration.plist` 不存在、setup 标记已写。然后用 r2103（或重新
   `./plj build`）跑一轮 `./plj test`，看 tzinit 之后是否进入数据迁移并到桌面。
2. **蜂窝数据**：较新一轮 CommCenter 已创建 WDS 客户端并初始化 IPv4/IPv6 控制通道，
   但 Internet 检查未通过，恢复后未见有效激活票据、WDS Start 或可用承载。先通过受支持的系统流程
   确认激活被接受，再验收同一开机中的承载、路由、IP/DNS 和双向收发；5G 标识不算联网。
   见[基带 README](x9/baseband/README.md#cellular-24a446)。
3. **相机**：旧桥因 UFS 可写前置条件不满足而退出，并不能解释系统工厂未发布。
   仅通过平台支持的工厂登记与宿主授权接入；使用公开 API 核验系统设备枚举，再单独验证真实采集。
   见 [相机 README](x9/camera/README.md)。
4. **音频与振动**：先补齐同版本同机型的 VAD、触感及 AU 资源，再分别核对系统端口发布、HAL 开始 IO、
   请求到达和实际输出。见 [扬声器 README](x9/audio/README-speaker.md)。
5. **显示卡顿**：六个进程因 I/O 错误没有着色器磁盘缓存；需要同一交互脚本前后对照再判断 GPU 原因。
   见 [NativeMetal V2](x9/metal/NativeV2/README.md)。
6. **App 闪屏**：完整 A/B 包配对且另行获准后，保持相同画面设置和固定曝光外拍。
   两版各自启动待稳，从同一桌面按“设置打开→回桌面，再电话打开→回桌面”交替做 6 组；
   每次进、退各停约 2 秒，记首开/重开与操作时刻。外拍优先 240 fps，一次操作保留开始前后画面。
   退出对照 `free/largest/retired/submitted_retired` 与 CA 提交，打开对照视图交接。
   真机验收要求基线复现开与关两类肉眼异常、候选所有相应操作都无闪。
   基线未复现、候选仍闪或画面不足，都不算真机通过。
7. **壁纸与状态栏**：壁纸先定位首个迁移错误的域和操作类型，不采集用户图片；
   状态栏对照同一版本的 418/402 pt 布局，锁屏与控制中心另计，桌面和设置须同时恢复时间及信号位置。
8. **快充**：补实际启用线、各物理所有者与 PM 通知，取得受保护的合同回读和经校准的输入采样；
   任一前置条件缺失不启动握手。

## 5. 子系统入口

| 子系统 | 文档 |
| --- | --- |
| 内核 overlay / XNU 补丁 | [x9/kernel/README.md](x9/kernel/README.md)、[x9/xnu/README.md](x9/xnu/README.md)、[iOS 27 补丁](x9/xnu/ios27/README.md) |
| 图形 | [x9/metal/README.md](x9/metal/README.md)、[NativeMetal V2](x9/metal/NativeV2/README.md) |
| 基带 / 通话 / 短信 | [x9/baseband/README.md](x9/baseband/README.md)、[docs/telephony/](docs/telephony/) |
| 蓝牙 | [x9/bluetooth/README.md](x9/bluetooth/README.md)、[docs/ios27/bt-port.md](docs/ios27/bt-port.md) |
| 相机 / 媒体 | [x9/camera/README.md](x9/camera/README.md)、[x9/hevc/](x9/hevc/) |
| 音频 / 振动 / 手电 | [x9/audio/README-speaker.md](x9/audio/README-speaker.md)、[x9/torch/README.md](x9/torch/README.md) |
| 充电 / 调度 | [x9/sched/README.md](x9/sched/README.md) |
| USB / AppSync | [x9/usb/README.md](x9/usb/README.md)、[x9/appsync/README.md](x9/appsync/README.md) |
| 研究报告 | [docs/README.md](docs/README.md) |

## 6. 历史

整理前的完整交接（逐轮构建命令、r85–r96 观察、iOS 16 时期的通话/短信/蓝牙排查）见
`git show 27ab81a0:NOTES.md`；更早的用 `git log -S'<关键字>' -- NOTES.md` 追溯。
历史里的 `x9/out` 路径大多已在 2026-12-15 清理中删除。
